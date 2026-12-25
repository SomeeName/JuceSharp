#pragma once

// The pieces a song is decoded in (PreloadDecode.h says why), and how one reader
// fills them. Load threads only.

#include "DecodeThreads.h"
#include "Int16PreloadSource.h"
#include "LoadResampler.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace dotcharter::preload
{

/// Output frames per piece. A stereo piece is just over 1 MB, which Windows
/// gives back to the system on free instead of keeping it in the heap.
inline constexpr int kPieceFrames = (1 << 17) + 512;

/// Threads per song, the calling one included. Several stems load at once.
inline constexpr int kMaxThreads = 4;

/// Planar float samples that nobody clears first: every one is written.
class FloatBlock
{
public:
    FloatBlock() = default;
    FloatBlock(int channels, int frames)
        : data_(new float[(size_t) channels * (size_t) frames]), stride_(frames) {}

    float*       channel(int c) noexcept       { return data_.get() + (size_t) c * (size_t) stride_; }
    const float* channel(int c) const noexcept { return data_.get() + (size_t) c * (size_t) stride_; }
    void free() noexcept { data_.reset(); }

private:
    std::unique_ptr<float[]> data_;
    int stride_ = 0;
};

/// Runs own() on the calling thread and helper(helpers) on up to `threads` - 1
/// others, and returns when all are done. Neither may throw. own() has to be able
/// to finish alone: Windows may give no more threads, and a helper only works
/// while it has a place among the decode threads (DecodeThreads.h).
template <typename Own, typename Helper>
void runWithHelpers(int threads, Own&& own, Helper&& helper)
{
    DecodeThreads::Helpers helpers;
    std::vector<std::thread> pool;
    try
    {
        pool.reserve((size_t) std::max(0, threads - 1));
        for (int t = 1; t < threads; ++t) pool.emplace_back([&] { helper(helpers); });
    }
    catch (...) {}
    own();
    helpers.finish();
    for (auto& t : pool) t.join();
}

/// The same, with a helper that keeps its place until it is done.
template <typename Own, typename Helper>
void runOnThreads(int threads, Own&& own, Helper&& helper)
{
    runWithHelpers(threads, own, [&helper](DecodeThreads::Helpers& helpers) { helpers.run(helper); });
}

inline int threadsFor(int pieces) noexcept
{
    return std::max(1, std::min({ DecodeThreads::shared().limit(), kMaxThreads, pieces }));
}

/// Reads frames [first, first + n) into dst[channel] with JUCE's own whole-file
/// call, so the sample format handling is the same.
inline bool readFrames(juce::AudioFormatReader& reader, float* const* dst, int channels,
                       juce::int64 first, int n, float gain)
{
    if (n <= 0) return true;
    juce::AudioBuffer<float> view(dst, channels, n);
    view.clear();   // a reader may leave out what a damaged file lacks
    if (! reader.read(&view, 0, n, first, true, true)) return false;
    if (gain != 1.0f) view.applyGain(gain);
    return true;
}

/// The pieces of one song on their way to int16.
class PieceSet
{
public:
    PieceSet(int channels, long long frames)
        : channels_(channels), frames_(frames),
          pieces_((size_t) ((frames + kPieceFrames - 1) / kPieceFrames))
    {}

    int       count()        const noexcept { return (int) pieces_.size(); }
    int       channels()     const noexcept { return channels_; }
    long long begin(int p)   const noexcept { return (long long) p * kPieceFrames; }
    long long end(int p)     const noexcept { return std::min(frames_, begin(p) + kPieceFrames); }
    int       length(int p)  const noexcept { return (int) (end(p) - begin(p)); }

    /// Storage for one piece. Throws std::bad_alloc.
    FloatBlock& allocate(int p)
    {
        auto& piece = pieces_[(size_t) p];
        piece = Piece{};   // a second attempt must not see the peaks of the first
        piece.samples = FloatBlock(channels_, length(p));
        return piece.samples;
    }

    FloatBlock& samples(int p) noexcept { return pieces_[(size_t) p].samples; }

    /// Notes the loudest samples of a filled piece.
    void measure(int p) noexcept
    {
        auto& piece = pieces_[(size_t) p];
        for (int c = 0; c < channels_; ++c)
        {
            const auto r = juce::FloatVectorOperations::findMinAndMax(piece.samples.channel(c), length(p));
            piece.lo = std::min(piece.lo, r.getStart());
            piece.hi = std::max(piece.hi, r.getEnd());
        }
    }

    /// Quantises every piece with one step for the whole song, freeing each
    /// piece on the way. Throws std::bad_alloc.
    std::unique_ptr<Int16PreloadSource> quantise()
    {
        float lo = 0.0f, hi = 0.0f;
        for (const auto& piece : pieces_) { lo = std::min(lo, piece.lo); hi = std::max(hi, piece.hi); }

        auto held = std::make_unique<Int16PreloadSource>(channels_, (int) frames_,
                                                         Int16PreloadSource::stepFor(lo, hi));
        std::atomic<int> next{ 0 };
        const auto storeAll = [&]() noexcept
        {
            for (int p; (p = next.fetch_add(1, std::memory_order_relaxed)) < count(); )
            {
                auto& samples = pieces_[(size_t) p].samples;
                for (int c = 0; c < channels_; ++c)
                    held->store(c, (int) begin(p), samples.channel(c), length(p));
                samples.free();
            }
        };
        runOnThreads(threadsFor(count()), storeAll, storeAll);
        return held;
    }

private:
    struct Piece { FloatBlock samples; float lo = 0.0f, hi = 0.0f; };

    int                channels_;
    long long          frames_;
    std::vector<Piece> pieces_;
};

/// A conversion to the device's rate, piece by piece.
struct Conversion
{
    const dcload::PolyphaseKernel& kernel;
    int l, m;

    /// Frames that two pieces next to each other both need, at most.
    int overlap() const noexcept { return 2 * kernel.halfTaps() + m / l + 2; }

    int largestInput(long long inFrames) const noexcept
    {
        return (int) std::min(inFrames, (long long) kPieceFrames * m / l + overlap());
    }

    dcload::InputRange inputOf(long long inFrames, const PieceSet& pieces, int p) const noexcept
    {
        return dcload::inputRangeFor(l, m, inFrames, pieces.begin(p), pieces.end(p));
    }

    /// `raw` starts at the file's frame `first`. The piece must have its storage.
    void convert(const FloatBlock& raw, long long first, long long inFrames, PieceSet& pieces, int p) const
    {
        for (int c = 0; c < pieces.channels(); ++c)
            dcload::resampleChannelRange(kernel, l, m, raw.channel(c), first, inFrames,
                                         pieces.samples(p).channel(c), pieces.begin(p), pieces.end(p));
    }
};

/// One reader that fills the input of pieces that follow each other. The start
/// of a piece's input overlaps the piece before it and is copied, so the reader
/// only ever moves forward.
class PieceInput
{
public:
    /// `from`: the first frame of the first piece's input. Unless that is 0, jump()
    /// has to come first.
    PieceInput(juce::AudioFormatReader& reader, int channels, float gain, long long from)
        : reader_(reader), channels_(channels), gain_(gain), readTo_(from) {}

    /// Takes the reader into the middle of the file. It starts up to 4096 frames
    /// early, at a multiple of 4096: JUCE's Ogg reader decodes in blocks of that
    /// size and mutes the rest of a block after a damaged spot, so its blocks have
    /// to be those of a reader that began at 0. `blocksEarlier` starts it that much
    /// earlier still. `landed` runs after the first read.
    template <typename Landed>
    bool jump(int blocksEarlier, Landed&& landed)
    {
        const auto early = (int) ((readTo_ - 1) % kReaderBlock) + 1;
        auto at = std::max(0ll, readTo_ - early - (long long) blocksEarlier * kReaderBlock);
        FloatBlock dropped(channels_, kReaderBlock);
        for (bool first = true; at < readTo_; first = false)
        {
            const auto n = (int) std::min((long long) kReaderBlock, readTo_ - at);
            if (! read(dropped, 0, at, n)) return false;
            at += n;
            if (first && ! landed()) return false;
        }
        return true;
    }

    /// Reads the frames `in` into `block`. `nextFirst` is where the next piece's
    /// input starts, or in.last. False when the reader failed; throws
    /// std::bad_alloc and whatever the reader throws.
    bool fill(FloatBlock& block, dcload::InputRange in, long long nextFirst)
    {
        begin(block, in);
        if (! readTo(block, in, in.last)) return false;
        finish(block, in, nextFirst);
        return true;
    }

    // The three steps of fill(), for a caller that may stop on the way.

    /// Puts the frames that were read already into `block` and returns the first
    /// one that wasn't.
    long long begin(FloatBlock& block, dcload::InputRange in)
    {
        const auto overlap = (int) (readTo_ - in.first);
        for (int c = 0; c < channels_ && overlap > 0; ++c) std::copy_n(tail_.channel(c), overlap, block.channel(c));
        return readTo_;
    }

    /// Reads on up to the frame `to`.
    bool readTo(FloatBlock& block, dcload::InputRange in, long long to)
    {
        if (! read(block, readTo_ - in.first, readTo_, (int) (to - readTo_))) return false;
        readTo_ = to;
        return true;
    }

    /// Keeps what the next piece needs again.
    void finish(const FloatBlock& block, dcload::InputRange in, long long nextFirst)
    {
        const auto keep = (int) (in.last - nextFirst);
        if (keep <= 0) return;
        tail_ = FloatBlock(channels_, keep);
        for (int c = 0; c < channels_; ++c) std::copy_n(block.channel(c) + (nextFirst - in.first), keep, tail_.channel(c));
    }

private:
    static constexpr int kReaderBlock = 4096;

    bool read(FloatBlock& block, long long at, long long first, int n)
    {
        std::vector<float*> dst((size_t) channels_);
        for (int c = 0; c < channels_; ++c) dst[(size_t) c] = block.channel(c) + at;
        return readFrames(reader_, dst.data(), channels_, first, n, gain_);
    }

    juce::AudioFormatReader& reader_;
    const int                channels_;
    const float              gain_;
    FloatBlock               tail_;      ///< the read frames the next piece needs again
    long long                readTo_;
};

} // namespace dotcharter::preload
