#pragma once

// Sums the sources of the stem group for their shared stretcher.
//
// It isn't a juce::MixerAudioSource for three reasons:
//   * that one resizes its scratch buffer whenever the block comes in another
//     buffer. The stretcher uses its own buffer and the pass-through path the one of
//     the device, so a speed change allocated memory on the audio thread.
//   * it can't add the song last. Song + (sum of the stems) is what the main mixer
//     made while the song wasn't in the group, and at 100 % not one bit may change.
//   * it changes its list, and so allocates, under the lock the callback waits for.

#include "RtDiag.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

namespace dotcharter
{

class TransportSource;

class StemGroupBus : public juce::PositionableAudioSource
{
public:
    /// `song` names the song. It is only compared with the sources, never used.
    explicit StemGroupBus(const std::atomic<TransportSource*>& song) : song_(song) {}

    // ---- control threads and the device thread ----

    void add(juce::AudioSource* source, const TransportSource* owner)
    {
        const std::lock_guard<std::mutex> control(control_);
        if (rate_ > 0.0) source->prepareToPlay(block_, rate_);
        auto next = inputs_;
        next.push_back({ source, owner });
        publish(next);
    }

    /// The callback no longer uses the source when this returns.
    void remove(juce::AudioSource* source)
    {
        const std::lock_guard<std::mutex> control(control_);
        auto next = inputs_;
        next.erase(std::remove_if(next.begin(), next.end(), [&](const Input& i) { return i.source == source; }), next.end());
        publish(next);
        source->releaseResources();
    }

    /// Lets sources of the group join it at the position it has been read to, between
    /// two blocks. `place` moves them there; it can run several times. `with` runs once,
    /// in the same step in which they start. With `fade` they fade in over one block.
    /// The callback goes on meanwhile and only leaves these sources out.
    template <typename IsJoining, typename Place, typename With>
    void join(IsJoining&& isJoining, Place&& place, With&& with, bool fade)
    {
        const std::lock_guard<std::mutex> control(control_);
        const auto letIn = [&]
        {
            for (auto& input : inputs_)
                if (isJoining(input.owner)) { input.held = false; if (fade) input.fadesInAt = blocks_; }
            with();
        };
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (auto& input : inputs_) if (isJoining(input.owner)) input.held = true;
        }
        for (int i = 0; i < kJoinTries; ++i)
        {
            const auto before = blocks_.load();
            place();
            const std::lock_guard<std::mutex> lock(mutex_);
            // Otherwise the group has been read on, and they would be behind.
            if (blocks_ == before) { letIn(); return; }
        }
        // Never seen. The callback waits for a few position changes here.
        const std::lock_guard<std::mutex> lock(mutex_);
        place();
        letIn();
    }

    void prepareToPlay(int blockSize, double sampleRate) override
    {
        const std::lock_guard<std::mutex> control(control_);
        block_ = juce::jmax(1, blockSize);
        rate_ = sampleRate;
        juce::AudioBuffer<float> scratch(kChannels, block_);
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            std::swap(scratch, scratch_);
        }
        for (const auto& input : inputs_) input.source->prepareToPlay(block_, rate_);
    }

    void releaseResources() override
    {
        const std::lock_guard<std::mutex> control(control_);
        for (const auto& input : inputs_) input.source->releaseResources();
        rate_ = 0.0;
    }

    // ---- the audio callback ----

    void getNextAudioBlock(const juce::AudioSourceChannelInfo& info) override
    {
        if (info.buffer == nullptr || info.numSamples <= 0) return;
        DCA_RT_LOCK_GUARD(mutex_, "stemGroupBusMutex");
        const int longest = scratch_.getNumSamples();
        if (inputs_.empty() || longest == 0) { info.clearActiveBufferRegion(); return; }
        for (int done = 0; done < info.numSamples; done += longest)
            mix({ info.buffer, info.startSample + done, std::min(longest, info.numSamples - done) });
    }

    // The group has no position of its own, every source has one.
    void        setNextReadPosition(juce::int64) override {}
    juce::int64 getNextReadPosition() const override { return 0; }
    juce::int64 getTotalLength() const override { return std::numeric_limits<juce::int64>::max(); }
    bool        isLooping() const override { return false; }
    void        setLooping(bool) override {}

private:
    struct Input
    {
        juce::AudioSource*     source;
        const TransportSource* owner;
        bool                   held = false;             ///< left out while it joins
        uint64_t               fadesInAt = kNever;       ///< the block it fades in
    };

    static constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
    static constexpr int kJoinTries = 100;

    /// More than any song has. An AudioBuffer that refers to 32 or more channels
    /// allocates its list of them.
    static constexpr int kChannels = 31;

    void mix(const juce::AudioSourceChannelInfo& info)
    {
        const auto* const song = song_.load(std::memory_order_relaxed);
        const Input* last = nullptr;
        bool first = true;
        for (const auto& input : inputs_)
        {
            if (input.held) continue;
            if (last == nullptr && input.owner == song) { last = &input; continue; }
            pull(input, info, first);
            first = false;
        }
        if (last != nullptr) pull(*last, info, first);
        else if (first) info.clearActiveBufferRegion();
        ++blocks_;
    }

    void pull(const Input& input, const juce::AudioSourceChannelInfo& info, bool first)
    {
        const bool fades = input.fadesInAt == blocks_;
        if (first)
        {
            input.source->getNextAudioBlock(info);
            if (fades) info.buffer->applyGainRamp(info.startSample, info.numSamples, 0.0f, 1.0f);
            return;
        }
        const int channels = std::min(info.buffer->getNumChannels(), kChannels);
        juce::AudioBuffer<float> part(scratch_.getArrayOfWritePointers(), channels, info.numSamples);
        input.source->getNextAudioBlock({ &part, 0, info.numSamples });
        if (fades) part.applyGainRamp(0, info.numSamples, 0.0f, 1.0f);
        for (int c = 0; c < channels; ++c) info.buffer->addFrom(c, info.startSample, part, c, 0, info.numSamples);
    }

    /// The old list ends up in `next` and is freed outside the lock.
    void publish(std::vector<Input>& next)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        inputs_.swap(next);
    }

    const std::atomic<TransportSource*>& song_;
    /// Keeps the calls above apart from each other. The callback never takes it.
    std::mutex control_;
    /// Held by the callback for its whole block, by others only to swap a pointer.
    std::mutex mutex_;
    std::vector<Input> inputs_;          ///< written under both
    std::atomic<uint64_t> blocks_{ 0 };  ///< blocks mixed so far, written under mutex_
    juce::AudioBuffer<float> scratch_;   ///< written under both
    int    block_ = 0;                   ///< under control_
    double rate_ = 0.0;                  ///< under control_
};

} // namespace dotcharter
