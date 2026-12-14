#pragma once

// Spots an ASIO device that stopped calling us (DotCharter #1340).
//
// When an ASIO interface is unplugged, the driver stops its buffer callbacks and
// sends a reset request. JUCE answers the request 500 ms later, ON THE MESSAGE
// THREAD, by closing the device and loading the driver again from scratch
// (ASIOAudioIODevice::timerCallback). With the hardware gone that reload can
// hang inside the driver, and every later message-thread call - the app's
// reopen included - then waits for ever behind it.
//
// The engine runs this check from a message-thread timer. When the callbacks of
// an open, playing ASIO device have been silent for longer than a few blocks,
// the engine closes the device itself. Closing it stops JUCE's reset timer
// (close() calls stopTimer()), so the reload never starts; the app's reopen then
// creates a fresh device once the interface is back.
//
// Pure logic with the clock passed in, so it can be tested without a device.

#include <algorithm>
#include <cstdint>

namespace dotcharter {

class DeviceSilenceWatch
{
public:
    /// Silence shorter than this never counts, however small the block.
    static constexpr double kMinSilenceMs = 200.0;
    /// ...and it must also cover this many blocks of the open device.
    static constexpr double kBlocksOfSilence = 4.0;

    struct Sample
    {
        const void* device   = nullptr; // the open device, or nullptr
        bool        eligible = false;   // an ASIO device that is open and playing,
                                        // and no control panel is up
        uint64_t    callbacks = 0;      // the engine's callback counter
        double      blockMs  = 0.0;     // one block of the open device, in ms
        double      nowMs    = 0.0;     // a monotonic clock
    };

    /// True when the device should be closed now. After a true the watch
    /// disarms until the device changes and its callbacks run again.
    bool tick(const Sample& s) noexcept
    {
        // A late tick means this thread was not running - the PC slept, or the
        // message thread was busy. Silence measured across that gap says
        // nothing about the driver, so start the measurement again.
        const bool lateTick = haveLastTick_ && (s.nowMs - lastTickMs_) > threshold(s.blockMs);
        lastTickMs_   = s.nowMs;
        haveLastTick_ = true;

        if (s.device != device_)
        {
            device_   = s.device;
            armed_    = false;
            count_    = s.callbacks;
            changeMs_ = s.nowMs;
            return false;
        }
        // Any change counts as a sign of life: the counter is reset to 0 by the
        // xrun-stats window, so it is not always rising.
        if (s.callbacks != count_ || lateTick)
        {
            armed_    = s.callbacks != count_ || armed_;
            count_    = s.callbacks;
            changeMs_ = s.nowMs;
            return false;
        }
        // Never seen a callback on this device yet (opened but not started):
        // nothing has stopped.
        if (! armed_ || ! s.eligible || s.device == nullptr)
        {
            changeMs_ = s.nowMs;
            return false;
        }
        if (s.nowMs - changeMs_ <= threshold(s.blockMs))
            return false;

        armed_ = false;
        return true;
    }

    /// How long the callbacks have been silent, for the log.
    double silentMs(double nowMs) const noexcept { return nowMs - changeMs_; }

    static double threshold(double blockMs) noexcept
    {
        return std::max(kMinSilenceMs, kBlocksOfSilence * blockMs);
    }

private:
    const void* device_       = nullptr;
    bool        armed_        = false;
    uint64_t    count_        = 0;
    double      changeMs_     = 0.0;
    double      lastTickMs_   = 0.0;
    bool        haveLastTick_ = false;
};

} // namespace dotcharter
