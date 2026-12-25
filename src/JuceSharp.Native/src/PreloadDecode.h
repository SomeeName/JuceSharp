#pragma once

// Decodes a whole song into the 16-bit samples a preloaded source plays
// (Int16PreloadSource), in pieces. Load threads only, never the audio callback.
//
// The old way held the song three times at once: as float at the file's rate,
// as float at the device's rate and as int16. For a stem of five minutes at
// 96 kHz that is 220 + 110 + 55 MB, times six stems opened together. Here one
// thread reads a piece while others convert the pieces before it, so the first
// buffer is gone and reading and converting overlap. A long song in a format that
// can be read from the middle is read by several threads, each its own part
// (PreloadSegments.h).
//
// The converted floats have to wait until the last piece is done, because the
// int16 step depends on the loudest sample of the whole song (stepFor). Each
// piece is freed as soon as it is stored.
//
// The samples have the same bits as decoding, converting and quantising the
// whole song at once: every output frame depends only on its own input window
// (dcload::resampleChannelRange), and a piece is read with that window's
// overlap. tests/preload_decode_test.cpp compares both.

#include "PreloadPieces.h"
#include "PreloadSegments.h"

namespace dotcharter::preload
{

struct Decoded
{
    std::unique_ptr<Int16PreloadSource> held;   ///< null when reading or allocating failed
    bool converted = false;                     ///< held at the device rate instead of the file's
};

/// Reads the song on the calling thread while helper threads convert what was
/// read. Only the calling thread touches the reader: a Windows Media (MP3)
/// reader belongs to the thread that opened it.
class ConvertingDecode
{
public:
    /// Throws std::bad_alloc.
    ConvertingDecode(juce::AudioFormatReader& reader, int channels, long long inFrames, float gain,
                     const Conversion& conversion, PieceSet& pieces)
        : inFrames_(inFrames), conversion_(conversion), pieces_(pieces), threads_(threadsFor(pieces.count())),
          input_(reader, channels, gain, 0)
    {
        // One block more than threads: the reader fills it while the others are converted.
        blocks_.resize((size_t) std::min(threads_ + 1, pieces.count()));
        for (auto& b : blocks_) b.samples = FloatBlock(channels, conversion.largestInput(inFrames));
        free_.reserve(blocks_.size());
        ready_.reserve(blocks_.size());
        for (auto& b : blocks_) free_.push_back(&b);
    }

    /// False when the reader failed or memory ran out. What else the reader
    /// throws comes out of here, once every thread has finished.
    bool run()
    {
        runWithHelpers(threads_, [this]() noexcept { readAll(); convertUntilClosed(); },
                                 [this](DecodeThreads::Helpers& helpers) noexcept { help(helpers); });
        if (thrown_) std::rethrow_exception(thrown_);
        return ! failed_;
    }

    int    threads()   const noexcept { return threads_; }
    /// Time spent converting, per thread.
    double convertMs() const noexcept { return (double) convertNs_ / 1.0e6 / threads_; }

private:
    struct Block { FloatBlock samples; int piece = 0; long long first = 0; };
    using Lock = std::unique_lock<std::mutex>;

    dcload::InputRange inputOf(int p) const noexcept
    {
        return conversion_.inputOf(inFrames_, pieces_, p);
    }

    void readAll() noexcept
    {
        Lock lock(mutex_);
        for (int p = 0; p < pieces_.count() && ! failed_; ++p)
        {
            // Every block is full: help converting instead of waiting.
            while (free_.empty())
            {
                if (! ready_.empty()) convertOne(lock);
                else changed_.wait(lock, [this] { return ! free_.empty() || ! ready_.empty(); });
            }
            Block* b = free_.back();
            free_.pop_back();
            lock.unlock();
            const bool ok = fill(*b, p);
            lock.lock();
            if (! ok) { failed_ = true; break; }
            ready_.push_back(b);
            changed_.notify_all();
        }
        closed_ = true;
        changed_.notify_all();
    }

    bool fill(Block& b, int p) noexcept
    {
        const auto in = inputOf(p);
        b.piece = p;
        b.first = in.first;
        try
        {
            return input_.fill(b.samples, in, p + 1 < pieces_.count() ? inputOf(p + 1).first : in.last);
        }
        catch (...)
        {
            thrown_ = std::current_exception();
            return false;
        }
    }

    void convertUntilClosed() noexcept
    {
        Lock lock(mutex_);
        for (;;)
        {
            changed_.wait(lock, [this] { return ! ready_.empty() || closed_; });
            if (ready_.empty()) return;
            convertOne(lock);
        }
    }

    /// Has a place among the decode threads only while it converts, so that songs
    /// whose reader is slow leave them to others.
    void help(DecodeThreads::Helpers& helpers) noexcept
    {
        const auto convertIfReady = [this]() noexcept { Lock lock(mutex_); if (! ready_.empty()) convertOne(lock); };
        do
        {
            Lock lock(mutex_);
            changed_.wait(lock, [this] { return ! ready_.empty() || closed_; });
            if (ready_.empty()) return;
        }
        while (helpers.run(convertIfReady));
    }

    /// Takes one filled block. Called with the lock held, converts without it.
    void convertOne(Lock& lock) noexcept
    {
        Block* b = ready_.back();
        ready_.pop_back();
        lock.unlock();
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = convert(*b);
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        lock.lock();
        convertNs_ += ns;
        if (! ok) failed_ = true;
        free_.push_back(b);
        changed_.notify_all();
    }

    bool convert(Block& b) noexcept
    {
        try
        {
            pieces_.allocate(b.piece);
            conversion_.convert(b.samples, b.first, inFrames_, pieces_, b.piece);
            pieces_.measure(b.piece);
            return true;
        }
        catch (...) { return false; }
    }

    const long long   inFrames_;
    const Conversion& conversion_;
    PieceSet&         pieces_;
    const int         threads_;
    PieceInput        input_;   ///< reading thread only

    std::exception_ptr thrown_;   ///< what the reader threw; reading thread only until run() ends
    std::mutex              mutex_;     ///< guards everything below
    std::condition_variable changed_;
    std::vector<Block>      blocks_;
    std::vector<Block*>     free_, ready_;
    long long               convertNs_ = 0;
    bool                    closed_ = false, failed_ = false;
};

/// Reads the song at its own rate.
inline bool readPieces(juce::AudioFormatReader& reader, int channels, float gain, PieceSet& pieces)
{
    std::vector<float*> dst((size_t) channels);
    for (int p = 0; p < pieces.count(); ++p)
    {
        auto& piece = pieces.allocate(p);
        for (int c = 0; c < channels; ++c) dst[(size_t) c] = piece.channel(c);
        if (! readFrames(reader, dst.data(), channels, pieces.begin(p), pieces.length(p), gain)) return false;
        pieces.measure(p);
    }
    return true;
}

/// An upsample whose ratio has no small whole numbers: JUCE's windowed sinc
/// carries state from start to end, so this one takes the whole song at once.
inline Decoded decodeWholeSong(juce::AudioFormatReader& reader, int channels, int frames, double toRate,
                               float gain, dcload::ResampleReport& report)
{
    Decoded out;
    juce::AudioBuffer<float> song;
    song.setSize(channels, frames);
    if (! readFrames(reader, song.getArrayOfWritePointers(), channels, 0, frames, gain)) return out;
    out.converted = dcload::resampleBufferWindowedSinc(song, reader.sampleRate, toRate, &report);
    out.held = std::make_unique<Int16PreloadSource>(song);
    return out;
}

/// Decodes `frames` frames and holds them as int16: at `toRate` when the engine
/// can convert to it, else at the file's own rate (toRate <= 0 asks for that).
/// `gain` is applied before anything else. With `openAgain` a long song is read
/// by several threads; the samples are the same.
inline Decoded decodeSong(juce::AudioFormatReader& reader, int channels, int frames, double toRate,
                          float gain, dcload::ResampleReport& report, const OpenAgain& openAgain = {})
{
    Decoded out;
    const DecodeThreads::Song place;
    try
    {
        const double fromRate = reader.sampleRate;
        int l = 0, m = 0;
        if (dcload::reduceRatio(fromRate, toRate, l, m))
        {
            const long long outFrames = dcload::outputFrameCount(frames, l, m);
            if (outFrames > (long long) std::numeric_limits<int>::max()) return out;
            const auto kernel = dcload::acquireKernel(l, m);
            if (kernel == nullptr) return out;
            if (outFrames > 0)   // a downsample of a few frames can round to nothing
            {
                const Conversion conversion{ *kernel, l, m };
                PieceSet pieces(channels, outFrames);
                double convertMs = 0.0;
                const int segments = decodeSegments(openAgain, reader, channels, frames, gain, &conversion, pieces, &convertMs);
                if (segments > 0)
                {
                    report.threads   = segments;
                    report.elapsedMs = convertMs;
                }
                else
                {
                    ConvertingDecode decode(reader, channels, frames, gain, conversion, pieces);
                    if (! decode.run()) return out;
                    report.threads   = decode.threads();
                    report.elapsedMs = decode.convertMs();
                }
                out.held      = pieces.quantise();
                out.converted = true;

                report.polyphase    = true;
                report.converted    = true;
                report.converter    = dcload::Converter::Polyphase;
                report.fromRate     = fromRate;
                report.toRate       = toRate;
                report.interpolate  = l;
                report.decimate     = m;
                report.tapsPerPhase = kernel->taps();
                return out;
            }
        }
        else if (dcload::loadCanConvert(fromRate, toRate))
        {
            return decodeWholeSong(reader, channels, frames, toRate, gain, report);
        }

        PieceSet pieces(channels, frames);
        if (decodeSegments(openAgain, reader, channels, frames, gain, nullptr, pieces) > 0
            || readPieces(reader, channels, gain, pieces)) out.held = pieces.quantise();
    }
    catch (const std::bad_alloc&) { out = Decoded{}; }
    return out;
}

} // namespace dotcharter::preload
