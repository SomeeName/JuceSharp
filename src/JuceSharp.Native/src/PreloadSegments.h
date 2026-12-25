#pragma once

// Decodes one song with several readers at once, each some segments of it (load
// threads only; PreloadDecode.h calls it).
//
// A WAV sample's place in the file is known, so its segments need no proof. For
// other formats it is up to the format whether a reader that jumped into the
// middle gives the samples of one that read up to there. So every join is proven:
// the reader of a segment goes on into the next one and compares each frame, bit
// for bit, until 4096 frames that aren't all silent were the same. When a frame
// differs, it decodes the next segment itself, and compares again at the one after.
// A segment without a sound proves nothing about its reader, so the reader before
// it checks all of it and the next join too.
//
// The first reader starts at the beginning. So whatever a proven reader gives is
// what one reader for the whole song would have given.

#include "PreloadPieces.h"
#include "PreloadReaders.h"

namespace dotcharter::preload
{

/// A segment has at least this many pieces, about 11 s: below that, opening the
/// file again and seeking cost more than they save.
inline constexpr int kMinSegmentPieces = 4;

class SegmentedDecode
{
public:
    /// `conversion` null: hold the file's own rate.
    SegmentedDecode(const OpenAgain& again, const juce::AudioFormatReader& like, int channels, long long inFrames,
                    float gain, const Conversion* conversion, PieceSet& pieces)
        : again_(again), like_(like), channels_(channels), inFrames_(inFrames), gain_(gain),
          conversion_(conversion), pieces_(pieces),
          threads_(threadsFor(pieces.count() / kMinSegmentPieces)),
          // Two for each thread: silent ones are done quickly, and then the threads
          // that had them share the others.
          segments_((size_t) std::min(2 * threads_, pieces.count() / kMinSegmentPieces))
    {}

    /// False when one reader has to decode the song instead: it is too short, or a
    /// reader that was proven right failed.
    bool run()
    {
        if (threads_ < 2) return false;
        // The last segment goes first: each reader waits for what the one after it
        // found, which so has always started, even when one thread does it all.
        std::atomic<int> left{ count() };
        const auto work = [&]() noexcept
        {
            for (int s; (s = left.fetch_sub(1, std::memory_order_relaxed) - 1) >= 0; ) Reader(*this, s).run();
        };
        runOnThreads(threads_, work, work);
        return ! failed_;
    }

    int    threads()   const noexcept { return threads_; }
    /// Segments that the reader before them had to decode again.
    int    redone()    const noexcept { return redone_; }
    /// Time spent converting, per thread.
    double convertMs() const noexcept { return (double) convertNs_ / 1.0e6 / threads_; }

private:
    static constexpr int kProofFrames = 4096;
    using Lock = std::unique_lock<std::mutex>;

    struct Segment
    {
        // What its own reader found, for the reader before it. Written until
        // `looked`, read after it.
        FloatBlock head;               ///< from the segment's first frame to the end of the part before it
        FloatBlock proof;              ///< the frames from the first sound after that
        long long  proofAt = 0;        ///< every frame between head and this one is silent
        int        proofFrames = 0;    ///< less than kProofFrames when the segment ended first

        // Guarded by mutex_.
        bool looked = false;
        bool joined = false;           ///< the reader before it found the same frames
        bool taken  = false;           ///< its reader is wrong or failed; the one before it does its pieces
        bool done   = false;           ///< its reader has stopped and writes nothing any more
    };

    int count() const noexcept { return (int) segments_.size(); }
    int firstPiece(int s) const noexcept { return (int) ((long long) pieces_.count() * s / count()); }

    dcload::InputRange inputOf(int p) const noexcept
    {
        return conversion_ != nullptr ? conversion_->inputOf(inFrames_, pieces_, p)
                                      : dcload::InputRange{ pieces_.begin(p), pieces_.end(p) };
    }

    /// Where the input of the piece after p starts.
    long long nextFirst(int p) const noexcept
    {
        return p + 1 < pieces_.count() ? inputOf(p + 1).first : inputOf(p).last;
    }

    /// The reader of one segment, on one thread.
    class Reader
    {
    public:
        Reader(SegmentedDecode& owner, int s) : o_(owner), s_(s), own_(owner.segments_[(size_t) s]) {}

        void run() noexcept
        {
            bool ok = false;
            try { ok = decode(); }
            catch (...) {}
            const std::lock_guard<std::mutex> lock(o_.mutex_);
            // Once it was found to be right, one reader would have failed here too.
            if (! ok && (s_ == 0 || own_.joined) && ! own_.taken) o_.failed_ = true;
            if (! ok) own_.taken = true;
            own_.looked = own_.done = true;
            o_.changed_.notify_all();
        }

    private:
        bool decode()
        {
            const int first = o_.firstPiece(s_), end = o_.firstPiece(s_ + 1);
            if (! start(o_.inputOf(first).first)) return false;
            if (o_.conversion_ != nullptr) raw_ = FloatBlock(o_.channels_, o_.conversion_->largestInput(o_.inFrames_));

            if (s_ > 0) startLooking(first);
            for (int p = first; p < end; ++p)
            {
                if (stopped()) return false;
                const auto in = o_.inputOf(p);
                auto& block = blockFor(p);
                if (! input_->fill(block, in, o_.nextFirst(p))) return false;
                if (s_ > 0 && ! o_.again_.exactSeeks) look(block, in);
                store(p, in);
            }
            if (o_.again_.exactSeeks) return true;
            if (s_ > 0) publish();
            // A reader that found no sound doesn't know whether it is right.
            return (s_ > 0 && own_.proofFrames < kProofFrames) || goOn();
        }

        /// Opens the reader and takes it to the frame `from`. When the jump takes too
        /// many guesses, tries again from about 10 and 40 s earlier: what lies
        /// between is mostly silence then, and quickly decoded.
        bool start(long long from)
        {
            for (const int blocksEarlier : { 0, 120, 480 })
            {
                limit_ = JumpLimit{};
                input_.reset();
                reader_ = o_.again_.open(limit_);
                if (reader_ == nullptr || reader_->lengthInSamples != o_.like_.lengthInSamples
                    || reader_->numChannels != o_.like_.numChannels
                    || ! juce::exactlyEqual(reader_->sampleRate, o_.like_.sampleRate)) return false;
                input_ = std::make_unique<PieceInput>(*reader_, o_.channels_, o_.gain_, from);
                if (from == 0) return true;

                limit_.seeksLeft = JumpLimit::kSeeks;
                const auto landed = [this]
                {
                    limit_.seeksLeft = std::numeric_limits<int>::max();
                    return ! limit_.gaveUp;
                };
                if (input_->jump(blocksEarlier, landed)) return true;
                if (! limit_.gaveUp || stopped()) return false;
            }
            return false;
        }

        // ---- its own segment ----

        FloatBlock& blockFor(int p) { return o_.conversion_ != nullptr ? raw_ : o_.pieces_.allocate(p); }

        void store(int p, dcload::InputRange in)
        {
            if (o_.conversion_ != nullptr)
            {
                o_.pieces_.allocate(p);
                const auto t0 = std::chrono::steady_clock::now();
                o_.conversion_->convert(raw_, in.first, o_.inFrames_, o_.pieces_, p);
                o_.convertNs_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - t0).count();
            }
            o_.pieces_.measure(p);
        }

        void startLooking(int first)
        {
            headAt_ = o_.inputOf(first).first;
            own_.proofAt = o_.inputOf(first - 1).last;
        }

        /// Notes the head, and then every frame from the first sound on until there
        /// are enough. Misses none: pieces follow each other without a gap.
        void look(const FloatBlock& block, dcload::InputRange in)
        {
            if (own_.looked) return;
            if (in.first == headAt_) own_.head = o_.copy(block, 0, (int) (own_.proofAt - headAt_));
            while (own_.proofFrames < kProofFrames)
            {
                const long long at = own_.proofAt + own_.proofFrames;
                const auto n = (int) std::min((long long) kProofFrames - own_.proofFrames, in.last - at);
                if (n <= 0) return;
                if (own_.proofFrames == 0)
                {
                    if (o_.silent(block, at - in.first, n)) { own_.proofAt += n; continue; }
                    own_.proof = FloatBlock(o_.channels_, kProofFrames);
                }
                for (int c = 0; c < o_.channels_; ++c)
                    std::copy_n(block.channel(c) + (at - in.first), n, own_.proof.channel(c) + own_.proofFrames);
                own_.proofFrames += n;
            }
            publish();
        }

        void publish()
        {
            const std::lock_guard<std::mutex> lock(o_.mutex_);
            own_.looked = true;
            o_.changed_.notify_all();
        }

        // ---- the segments after it ----

        /// Compares with the segments after its own until one is proven, and
        /// decodes those that differ.
        bool goOn()
        {
            for (int t = s_ + 1; t < o_.count(); ++t)
            {
                auto& next = o_.segments_[(size_t) t];
                bool mine = false;
                {
                    Lock lock(o_.mutex_);
                    o_.changed_.wait(lock, [&] { return next.looked || o_.failed_ || own_.taken; });
                    if (o_.failed_ || own_.taken) return false;
                    mine = next.taken;
                }
                const int first = o_.firstPiece(t), end = o_.firstPiece(t + 1);
                if (mine) { if (! takeOver(next)) return false; }
                for (int p = first; p < end; ++p)
                {
                    if (stopped()) return false;
                    const auto in = o_.inputOf(p);
                    if (! mine)
                    {
                        const auto found = compare(next, p == first, p);
                        if (found == Found::Failed) return false;
                        if (found == Found::Proof)
                        {
                            const std::lock_guard<std::mutex> lock(o_.mutex_);
                            if (! next.taken) { next.joined = true; return true; }
                        }
                        if (found == Found::Same) continue;

                        // Different, or its reader failed meanwhile. The pieces before
                        // this one were the same, so they stay.
                        if (! takeOver(next)) return false;
                        mine = true;
                        auto& block = spare();
                        if (! input_->readTo(block, in, in.last)) return false;
                        input_->finish(block, in, o_.nextFirst(p));
                        if (o_.conversion_ == nullptr)
                        {
                            auto& out = o_.pieces_.allocate(p);
                            for (int c = 0; c < o_.channels_; ++c)
                                std::copy_n(block.channel(c), o_.pieces_.length(p), out.channel(c));
                        }
                    }
                    else if (! input_->fill(blockFor(p), in, o_.nextFirst(p))) return false;
                    store(p, in);
                }
            }
            return true;
        }

        enum class Found { Same, Proof, Different, Failed };

        /// Reads piece `p` of the next segment, in small steps and only as far as
        /// needed, and compares it with what that segment's reader found.
        Found compare(const Segment& next, bool head, int p)
        {
            const auto in = o_.inputOf(p);
            auto& block = spare();
            const long long from = input_->begin(block, in);
            if (head && ! o_.same(block, 0, next.head, 0, (int) (from - in.first))) return Found::Different;
            for (long long at = from; at < in.last; )
            {
                const bool sound = at >= next.proofAt;
                const long long proofEnd = next.proofAt + next.proofFrames;
                const auto to = std::min({ at + kProofFrames, in.last, sound ? proofEnd : next.proofAt });
                if (stopped() || ! input_->readTo(block, in, to)) return Found::Failed;
                const auto n = (int) (to - at);
                if (sound ? ! o_.same(block, at - in.first, next.proof, at - next.proofAt, n)
                          : ! o_.silent(block, at - in.first, n)) return Found::Different;
                at = to;
                if (at == proofEnd && next.proofFrames == kProofFrames) return Found::Proof;
            }
            input_->finish(block, in, o_.nextFirst(p));
            return Found::Same;
        }

        /// Stops the reader of a segment for good, so its pieces can be written.
        bool takeOver(Segment& next)
        {
            Lock lock(o_.mutex_);
            next.taken = true;
            ++o_.redone_;
            o_.changed_.notify_all();
            o_.changed_.wait(lock, [&] { return next.done || o_.failed_ || own_.taken; });
            return ! o_.failed_ && ! own_.taken;
        }

        /// Input that doesn't go into a piece right away.
        FloatBlock& spare()
        {
            if (o_.conversion_ != nullptr) return raw_;
            if (! hasSpare_) spare_ = FloatBlock(o_.channels_, kPieceFrames);
            hasSpare_ = true;
            return spare_;
        }

        bool stopped()
        {
            const std::lock_guard<std::mutex> lock(o_.mutex_);
            return o_.failed_ || own_.taken;
        }

        SegmentedDecode& o_;
        const int        s_;
        Segment&         own_;
        JumpLimit        limit_;     ///< before the reader, which uses it
        std::unique_ptr<juce::AudioFormatReader> reader_;
        std::unique_ptr<PieceInput>              input_;
        FloatBlock raw_, spare_;
        bool       hasSpare_ = false;
        long long  headAt_ = 0;
    };

    FloatBlock copy(const FloatBlock& from, long long at, int n) const
    {
        FloatBlock out(channels_, n);
        for (int c = 0; c < channels_; ++c) std::copy_n(from.channel(c) + at, n, out.channel(c));
        return out;
    }

    bool same(const FloatBlock& a, long long aAt, const FloatBlock& b, long long bAt, int n) const noexcept
    {
        for (int c = 0; c < channels_; ++c)
            if (std::memcmp(a.channel(c) + aAt, b.channel(c) + bAt, (size_t) n * sizeof(float)) != 0) return false;
        return true;
    }

    bool silent(const FloatBlock& a, long long at, int n) const noexcept
    {
        for (int c = 0; c < channels_; ++c)
        {
            const float* x = a.channel(c) + at;
            if (std::any_of(x, x + n, [](float v) { return ! juce::exactlyEqual(v, 0.0f); })) return false;
        }
        return true;
    }

    const OpenAgain&               again_;
    const juce::AudioFormatReader& like_;
    const int                      channels_;
    const long long                inFrames_;
    const float                    gain_;
    const Conversion*              conversion_;
    PieceSet&                      pieces_;
    const int                      threads_;
    std::vector<Segment>           segments_;
    std::atomic<long long>         convertNs_{ 0 };

    std::mutex              mutex_;    ///< guards the rest and the flags of every segment
    std::condition_variable changed_;
    int                     redone_ = 0;
    bool                    failed_ = false;
};

/// Fills every piece with several readers and returns how many, or 0 when one
/// reader has to do it.
inline int decodeSegments(const OpenAgain& again, const juce::AudioFormatReader& like, int channels, long long inFrames,
                          float gain, const Conversion* conversion, PieceSet& pieces,
                          double* convertMs = nullptr)
{
    if (again.open == nullptr) return 0;
    SegmentedDecode decode(again, like, channels, inFrames, gain, conversion, pieces);
    if (! decode.run()) return 0;
    if (convertMs != nullptr) *convertMs = decode.convertMs();
    return decode.threads();
}

} // namespace dotcharter::preload
