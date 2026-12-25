#pragma once

// The samples of a loaded song, and the change from plain to packed while it plays.
//
// Three sides use them. The audio callback reads and never waits. The packer
// (PreloadPacker.h) puts packed samples next to the plain ones and frees the plain
// ones once no block can still read them. A control thread copies samples out.
//
// The handover is two atomics. The callback says "I read" and then looks which
// samples there are; the packer offers the packed ones and then looks whether
// somebody reads. Both are sequentially consistent, so at least one of them sees
// the other: a block that may still use the plain samples is always noticed.

#include "PackedSamples.h"

#include <juce_core/juce_core.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace dotcharter
{

class PreloadedSamples
{
public:
    /// Room for the plain samples. Load threads only; throws std::bad_alloc.
    PreloadedSamples(int channels, int frames) : channels_(channels), frames_(frames)
    {
        const size_t total = (size_t) channels_ * (size_t) frames_;
        plain_.malloc(total == 0 ? 1 : total);   // HeapBlock throws on failure (JUCE_EXCEPTIONS)
        if (plain_.get() == nullptr) throw std::bad_alloc();
    }

    int channels() const noexcept { return channels_; }
    int frames()   const noexcept { return frames_; }

    /// The plain samples of one channel. For the load thread, and for the packer
    /// before its swapIn.
    int16_t*       plain(int ch) noexcept       { return plain_.get() + (size_t) ch * (size_t) frames_; }
    const int16_t* plain(int ch) const noexcept { return plain_.get() + (size_t) ch * (size_t) frames_; }

    /// Whether new readers get the packed samples.
    bool isPacked() const noexcept { return offered_.load() != nullptr; }

    // ---- the audio callback; loads and stores only ----

    /// Around everything one block reads. One reader at a time.
    class Read
    {
    public:
        explicit Read(PreloadedSamples& s) noexcept : samples_(s)
        {
            samples_.reading_.store(true);
            packed_ = samples_.offered_.load();
        }
        ~Read() { samples_.reading_.store(false, std::memory_order_release); }
        Read(const Read&) = delete;
        Read& operator=(const Read&) = delete;

        /// Null while the plain samples are the ones to read.
        const PackedSamples* packed() const noexcept { return packed_; }

    private:
        PreloadedSamples&    samples_;
        const PackedSamples* packed_;
    };

    // ---- the packer ----

    /// Offers `packed`, which must have the same samples, to every block from now on.
    void offer(std::unique_ptr<const PackedSamples> packed) noexcept
    {
        packed_ = std::move(packed);
        offered_.store(packed_.get());
    }

    /// After offer(): frees the plain samples if no block can still read them.
    /// False means try again a little later.
    bool freePlain()
    {
        if (reading_.load()) return false;
        juce::HeapBlock<int16_t> old;
        {
            const std::lock_guard<std::mutex> lock(copying_);
            old.swapWith(plain_);
            plainFreed_ = true;
        }
        return true;
    }

    /// The source was closed: packing it is no longer worth anything.
    void drop() noexcept          { dropped_.store(true, std::memory_order_relaxed); }
    bool isDropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

    // ---- control threads ----

    /// Copies n samples of one channel, whichever way they are held.
    void copy(int ch, int first, int n, int16_t* dst) const
    {
        const std::lock_guard<std::mutex> lock(copying_);
        if (! plainFreed_) { std::copy_n(plain(ch) + first, n, dst); return; }
        constexpr int size = PackedSamples::kBlockFrames;
        std::vector<int16_t> block((size_t) (channels_ * size));
        while (n > 0)
        {
            const int at = first % size, take = std::min(n, size - at);
            packed_->unpack(first / size, block.data());
            std::copy_n(block.data() + ch * size + at, take, dst);
            dst += take; first += take; n -= take;
        }
    }

    /// Bytes of samples, both kinds while both exist.
    int64_t bytesHeld() const
    {
        const std::lock_guard<std::mutex> lock(copying_);
        const auto* packed = offered_.load();
        return (plainFreed_ ? 0 : (int64_t) channels_ * frames_ * (int64_t) sizeof(int16_t))
             + (packed != nullptr ? packed->bytes() : 0);
    }

    // What the engine's preload budget was charged for this song. The packer gives
    // a part back and the closing source the rest, on two threads.
    void    charge(int64_t bytes) noexcept { charged_.store(bytes); }
    int64_t charged() const noexcept       { return charged_.load(); }
    int64_t takeCharge() noexcept          { return charged_.exchange(0); }
    /// Lowers the charge to `bytes` and returns the difference. 0 after takeCharge().
    int64_t lowerCharge(int64_t bytes) noexcept
    {
        auto now = charged_.load();
        while (now > bytes)
            if (charged_.compare_exchange_weak(now, bytes)) return now - bytes;
        return 0;
    }

private:
    const int                            channels_, frames_;
    juce::HeapBlock<int16_t>             plain_;
    std::unique_ptr<const PackedSamples> packed_;
    std::atomic<const PackedSamples*>    offered_{ nullptr };
    std::atomic<bool>                    reading_{ false };
    std::atomic<bool>                    dropped_{ false };
    std::atomic<int64_t>                 charged_{ 0 };
    mutable std::mutex                   copying_;   ///< plain_ going away; never the callback
    bool                                 plainFreed_ = false;   ///< guarded by copying_
};

} // namespace dotcharter
