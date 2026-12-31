// Where the volumes of the guitar and of the chart sounds work, for one seat.
// Audio thread only: no allocation, no lock.
//
// A volume must work BEHIND an amp. In front of it, it changes the distortion.
// With two rigs (dsp/RigPair.h) that is easy: each sound has its own rig, and each
// rig its own volume behind it. But a VST3 behind the rig, the sandbox and the game
// insert exist only once and hear the sum. There, the loudest sound that is playing
// decides: its volume works behind the stage. The others are turned down in front of
// it, by their distance to the loudest. So a sound that plays alone always has its
// volume behind the stage, and the loudness is right in every case.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace dotcharter
{

/// The common volume behind a stage that several sounds share.
template <int Parties>
class SharedLevel
{
public:
    /// A sound that was silent for this long no longer decides.
    static constexpr float kHoldSeconds = 3.0f;
    /// How fast the common volume moves when another sound becomes the loudest.
    static constexpr float kDbPerSecond = 240.0f;

    void start(float level) noexcept
    {
        value_ = level;
        loudest_ = -1;
        moving_ = false;
        quiet_.fill(kHoldSeconds);
    }

    /// Once per block and sound.
    void heard(int party, bool sound, float blockSeconds) noexcept
    {
        float& quiet = quiet_[(size_t) party];
        quiet = sound ? 0.0f : std::min(kHoldSeconds, quiet + blockSeconds);
    }

    /// The volume behind the stage for this block.
    float next(const std::array<float, Parties>& levels, float blockSeconds) noexcept
    {
        int best = -1;
        for (int i = 0; i < Parties; ++i)
        {
            const float level = levels[(size_t) i];
            if (quiet_[(size_t) i] >= kHoldSeconds || level <= 0.0f) continue;
            if (best < 0 || level > levels[(size_t) best] || (level == levels[(size_t) best] && i == loudest_)) best = i;
        }
        if (best < 0 && loudest_ < 0)
        {
            value_ = *std::max_element(levels.begin(), levels.end());
            return value_;
        }
        if (best < 0) best = loudest_;
        // Only while the other sound plays, a jump could be heard.
        if (best != loudest_)
            moving_ = loudest_ >= 0 && levels[(size_t) loudest_] > 0.0f && quiet_[(size_t) loudest_] < kHoldSeconds;
        loudest_ = best;

        const float target = levels[(size_t) best];
        if (moving_)
        {
            const float step = std::pow(10.0f, kDbPerSecond * blockSeconds / 20.0f);
            // From near silence it would take too long.
            value_ = std::max(value_, 0.25f * target);
            if (target > value_ * step)      value_ *= step;
            else if (target < value_ / step) value_ /= step;
            else                             moving_ = false;
        }
        if (! moving_) value_ = target;
        return value_;
    }

    /// The volume in front of the stage for a sound with this level.
    float front(float level) const noexcept
    {
        if (level == value_) return 1.0f;
        return value_ > 0.0f ? std::min(1.0f, level / value_) : (level > 0.0f ? 1.0f : 0.0f);
    }

    bool decides(int party) const noexcept { return party == loudest_; }

private:
    std::array<float, Parties> quiet_ = filled(kHoldSeconds);
    float value_   = 1.0f;
    int   loudest_ = -1;    // -1: none was heard yet
    bool  moving_  = false;

    static std::array<float, Parties> filled(float v) noexcept
    {
        std::array<float, Parties> a {};
        a.fill(v);
        return a;
    }
};

/// One seat's volumes and what the last block ended on, so each change is a ramp.
template <int MaxSeats>
struct SeatLevels
{
    /// Every seat's chart sound and the routed instrument.
    static constexpr int kSources = MaxSeats + 1;
    /// After this long without a chart sound, the echoes in the chart's rig have faded out.
    static constexpr float kEchoSeconds = 10.0f;
    static constexpr float kEchoFadeSeconds = 2.0f;

    SharedLevel<kSources>     sources;     // in front of the chart's own rig
    SharedLevel<kSources + 1> together;    // in front of a stage that everything shares; party 0 is the guitar
    std::array<float, kSources> sourceFront {};
    float guitarRig = 1.0f;     // behind the guitar's rig
    float chartRig  = 1.0f;     // behind the chart's rig
    float chartLevel = 1.0f;    // the chart's volume
    float chartMakeup = 1.0f;   // what the lower level in front of the chart's rig costs a clean tone
    float behind    = 1.0f;     // behind the shared stages
    float behindFrom = 1.0f;    // where this block's ramp to `behind` starts
    float chartQuiet  = kEchoSeconds;   // since the chart's rig last had input
    float editQuiet   = kEchoSeconds;   // since the chart's rig was last edited
    float sharedQuiet = kEchoSeconds;   // the same for a chart sound in the guitar's rig
    float guitarQuiet = 0.0f;           // since the guitar was muted or has no input
    bool  chartRigRuns = false;
    unsigned chartRigEdits  = 0;
    unsigned guitarRigEdits = 0;
    bool  pluginsBehind = false;        // a VST3 or the sandbox ran in the last block

    void start(float guitarGain) noexcept
    {
        *this = {};
        guitarRig = 1.0f;
        behind    = guitarGain;
        sources.start(1.0f);
        together.start(guitarGain);
    }

    float echoGain() const noexcept
    {
        return std::clamp((kEchoSeconds - chartQuiet) / kEchoFadeSeconds, 0.0f, 1.0f);
    }
};

} // namespace dotcharter
