#pragma once

// How many threads may decode songs at the same time, in the whole process.
// Load threads only, never the audio callback.
//
// Six stems open together, and each can use several threads. Half of the CPUs
// stay free for live play, the picture and plug-ins, so this counts the threads
// of all songs together.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#endif

namespace dotcharter
{

class DecodeThreads
{
public:
    static DecodeThreads& shared()
    {
        static DecodeThreads threads(std::max(1, usableCpus() / 2));
        return threads;
    }

    explicit DecodeThreads(int limit) : limit_(limit) {}

    int limit() const noexcept { return limit_; }

    /// The most threads that ever had a place at once.
    int peak() const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return peak_;
    }

    /// Whether no song has been decoded for `time`, and none is now.
    bool idleFor(std::chrono::steady_clock::duration time) const
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return used_ == 0 && songsWaiting_ == 0 && std::chrono::steady_clock::now() - lastUsed_ >= time;
    }

    /// A place for the thread that opens a song. Waits until one is free, and
    /// goes before the helpers of other songs, so every song gets on.
    class Song
    {
    public:
        explicit Song(DecodeThreads& threads = shared()) : threads_(threads)
        {
            std::unique_lock<std::mutex> lock(threads_.mutex_);
            ++threads_.songsWaiting_;
            threads_.changed_.wait(lock, [this] { return threads_.used_ < threads_.limit_; });
            --threads_.songsWaiting_;
            threads_.add(1);
            // A helper that woke up before this song went back to sleep, and a
            // place can still be free for it.
            threads_.changed_.notify_all();
        }
        ~Song() { threads_.leave(); }
        Song(const Song&) = delete;
        Song& operator=(const Song&) = delete;

    private:
        DecodeThreads& threads_;
    };

    /// The helpers of one job. A helper that waits for a place gives up when the
    /// job is done without it.
    class Helpers
    {
    public:
        explicit Helpers(DecodeThreads& threads = shared()) : threads_(threads) {}

        /// Runs `work` in a place. False when the job was done before one was free.
        template <typename Work>
        bool run(Work&& work)
        {
            {
                std::unique_lock<std::mutex> lock(threads_.mutex_);
                threads_.changed_.wait(lock, [this]
                    { return done_ || (threads_.used_ < threads_.limit_ && threads_.songsWaiting_ == 0); });
                if (done_) return false;
                threads_.add(1);
            }
            work();
            threads_.leave();
            return true;
        }

        void finish()
        {
            const std::lock_guard<std::mutex> lock(threads_.mutex_);
            done_ = true;
            threads_.changed_.notify_all();
        }

    private:
        DecodeThreads& threads_;
        bool done_ = false;   ///< guarded by threads_.mutex_
    };

    /// Takes up to `wanted` places that are free right now, for leave().
    int take(int wanted)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const int n = songsWaiting_ > 0 ? 0 : std::clamp(limit_ - used_, 0, std::max(0, wanted));
        add(n);
        return n;
    }

    void leave(int places = 1)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        used_ -= places;
        lastUsed_ = std::chrono::steady_clock::now();
        changed_.notify_all();
    }

private:
    void add(int n) noexcept
    {
        used_ += n;
        peak_ = std::max(peak_, used_);
    }

    /// The CPUs this process may use: a player can keep it off some of them.
    static int usableCpus() noexcept
    {
#if defined(_WIN32)
        DWORD_PTR process = 0, system = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process != 0)
        {
            int n = 0;
            for (; process != 0; process &= process - 1) ++n;
            return n;
        }
#endif
        return (int) std::max(1u, std::thread::hardware_concurrency());
    }

    const int               limit_;
    mutable std::mutex      mutex_;   ///< guards everything below
    std::condition_variable changed_;
    int                     used_ = 0, songsWaiting_ = 0, peak_ = 0;
    std::chrono::steady_clock::time_point lastUsed_ = std::chrono::steady_clock::now();
};

} // namespace dotcharter
