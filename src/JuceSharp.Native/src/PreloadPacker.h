#pragma once

// Packs loaded songs in the background, one after the other, so that opening a
// song costs nothing extra. One thread per engine, with low priority. It starts
// when no song has been decoded for a while, rests as long as it works, and stops
// for every song that opens.

#include "DecodeThreads.h"
#include "PreloadedSamples.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace dotcharter
{

class PreloadPacker
{
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kQuiet{ 2000 };
    /// Then it rests as long. Shorter rests than this are not reliable on Windows.
    static constexpr std::chrono::milliseconds kWorkAtOnce{ 8 };

    /// `giveBack` returns bytes to the preload budget, from the packer's thread.
    explicit PreloadPacker(std::function<void(int64_t)> giveBack, std::chrono::milliseconds quiet = kQuiet,
                           DecodeThreads& decoding = DecodeThreads::shared())
        : giveBack_(std::move(giveBack)), decoding_(decoding), quiet_(quiet)
    {}

    ~PreloadPacker() { stop(); }
    PreloadPacker(const PreloadPacker&) = delete;
    PreloadPacker& operator=(const PreloadPacker&) = delete;

    /// Packs `samples` later. When there is no memory or thread for that, the song
    /// simply stays as it is. A song that is closed before its turn is freed then
    /// and there, so a song change gives the memory back before the next one loads.
    void add(const std::shared_ptr<PreloadedSamples>& samples) noexcept
    {
        try
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) return;
            if (! thread_.joinable()) thread_ = std::thread([this] { run(); });
            waiting_.push_back(samples);
            changed_.notify_all();
        }
        catch (...) {}
    }

    /// Ends the thread, within a few milliseconds. Songs it didn't get to stay plain.
    void stop()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            changed_.notify_all();
        }
        if (! thread_.joinable()) return;
        // Somebody waits for it now, so it may not starve behind other work.
        setPriority(thread_.native_handle(), false);
        thread_.join();
    }

    /// Waits until every added song is done. False after `limit` (tests).
    bool waitUntilDone(std::chrono::milliseconds limit)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return waiting_.empty() && ! working_; });
    }

    /// How long no song may have been decoded before packing starts (tests).
    void setQuiet(std::chrono::milliseconds quiet)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        quiet_ = quiet;
        changed_.notify_all();
    }

    /// Called with the packed samples before they are compared (tests).
    void setBeforeCheck(std::function<void(PackedSamples&)> change)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        beforeCheck_ = std::move(change);
    }

private:
    void run()
    {
        setPriority(thisThread(), true);
        std::unique_lock<std::mutex> lock(mutex_);
        while (! stop_)
        {
            if (waiting_.empty()) { changed_.wait(lock); continue; }
            if (waiting_.front().expired())
            {
                waiting_.pop_front();
                changed_.notify_all();
                continue;
            }
            if (! decoding_.idleFor(quiet_)) { changed_.wait_for(lock, std::chrono::milliseconds(50)); continue; }
            auto samples = waiting_.front().lock();
            waiting_.pop_front();
            if (samples == nullptr) { changed_.notify_all(); continue; }
            working_ = true;
            lock.unlock();
            try { pack(*samples); }
            catch (const std::bad_alloc&) {}   // stays plain
            samples.reset();   // may be the last one to hold a closed song
            lock.lock();
            working_ = false;
            changed_.notify_all();
        }
    }

    void pack(PreloadedSamples& samples)
    {
        const int channels = samples.channels(), frames = samples.frames();
        PackedSamples::Packer packer(samples.plain(0), channels, frames);
        // Worth it from an eighth on.
        const int64_t most = (int64_t) channels * frames * (int64_t) sizeof(int16_t) / 8 * 7;
        Clock::duration worked{ 0 };
        while (! packer.done())
            if (! doOnePart(samples, worked, [&] { packer.next(); return packer.bytes() <= most; })) return;
        if (frames == 0) return;

        auto packed = std::make_unique<PackedSamples>(packer.finish());
        if (const auto change = beforeCheck()) change(*packed);
        // The song stays plain unless every sample comes back the same. This also
        // brings the code and the packed samples into memory, so that the callback
        // isn't the first to touch them.
        std::vector<int16_t> block((size_t) channels * PackedSamples::kBlockFrames);
        for (int part = 0; part < packed->parts(); ++part)
            if (! doOnePart(samples, worked, [&] { return packed->partIsSame(part, samples.plain(0), block.data()); })) return;

        samples.offer(std::move(packed));
        // A block is over within milliseconds. With a stopped device nobody reads.
        while (! samples.freePlain())
            if (samples.isDropped() || ! rest(std::chrono::milliseconds(1))) return;
        if (const auto less = samples.lowerCharge(samples.bytesHeld()); less > 0) giveBack_(less);
    }

    /// Does `work` when nothing is loading, and rests when it is time to. False when
    /// `work` gives up, the song was closed or the engine ends.
    template <typename Work>
    bool doOnePart(const PreloadedSamples& samples, Clock::duration& worked, Work&& work)
    {
        if (! waitForQuiet(samples)) return false;
        const auto start = Clock::now();
        if (! work()) return false;
        worked += Clock::now() - start;
        return worked < kWorkAtOnce || rest(std::exchange(worked, Clock::duration::zero()));
    }

    std::function<void(PackedSamples&)> beforeCheck()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return beforeCheck_;
    }

    /// False when the song was closed or the engine ends.
    bool waitForQuiet(const PreloadedSamples& samples)
    {
        for (;;)
        {
            if (samples.isDropped()) return false;
            std::unique_lock<std::mutex> lock(mutex_);
            if (stop_) return false;
            if (decoding_.idleFor(quiet_)) return true;
            changed_.wait_for(lock, std::chrono::milliseconds(5));   // soon, because it holds a song
        }
    }

    /// Waits. False when the engine ends.
    bool rest(Clock::duration time)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return ! changed_.wait_for(lock, time, [this] { return stop_; });
    }

#if defined(_WIN32)
    static HANDLE thisThread() noexcept { return GetCurrentThread(); }
    // Not Windows' background mode: that marks the memory as the first to be paged
    // out, and the callback reads it.
    static void setPriority(HANDLE thread, bool low) noexcept
    {
        SetThreadPriority(thread, low ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_NORMAL);
    }
#else
    static int  thisThread() noexcept { return 0; }
    template <typename Handle> static void setPriority(Handle, bool) noexcept {}
#endif

    const std::function<void(int64_t)>             giveBack_;
    DecodeThreads&                                 decoding_;
    std::mutex                                     mutex_;   ///< guards everything below
    std::chrono::milliseconds                      quiet_;
    std::function<void(PackedSamples&)>            beforeCheck_;
    std::condition_variable                        changed_;
    std::deque<std::weak_ptr<PreloadedSamples>>    waiting_;
    bool                                           working_ = false, stop_ = false;
    std::thread                                    thread_;
};

} // namespace dotcharter
