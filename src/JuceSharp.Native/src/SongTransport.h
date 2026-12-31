#pragma once

// juce::AudioTransportSource that knows how far it has read ahead of its output. Its
// resampler keeps a few frames back, also when it has nothing to convert, so another
// source that starts at the read position would be late by them.

#include <juce_audio_devices/juce_audio_devices.h>

#include <atomic>

namespace dotcharter
{

class SongTransport final : public juce::AudioTransportSource
{
public:
    /// The position of the next frame that comes out, at the device rate. Exact between
    /// two blocks. A song that has been read to its end is over: nothing held back comes out.
    juce::int64 nextOutputPosition() const
    {
        return getNextReadPosition() - (hasStreamFinished() ? 0 : heldBack_.load(std::memory_order_relaxed));
    }

    void setNextReadPosition(juce::int64 position) override
    {
        AudioTransportSource::setNextReadPosition(position);
        heldBack_.store(0, std::memory_order_relaxed);
    }

    void prepareToPlay(int block, double rate) override
    {
        AudioTransportSource::prepareToPlay(block, rate);
        heldBack_.store(0, std::memory_order_relaxed);
    }

    void getNextAudioBlock(const juce::AudioSourceChannelInfo& info) override
    {
        if (heldBack_.load(std::memory_order_relaxed) != 0) { AudioTransportSource::getNextAudioBlock(info); return; }
        // The first block reads them, every other one only as much as it gives.
        const auto before = getNextReadPosition();
        AudioTransportSource::getNextAudioBlock(info);
        const auto read = getNextReadPosition() - before;
        if (read > info.numSamples) heldBack_.store((int) (read - info.numSamples), std::memory_order_relaxed);
    }

private:
    std::atomic<int> heldBack_{ 0 };
};

} // namespace dotcharter
