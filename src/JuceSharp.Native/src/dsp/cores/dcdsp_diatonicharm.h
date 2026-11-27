// dcdsp_diatonicharm.h — DiatonicHarmCore: an "intelligent" harmonizer pedal
// (the twin-guitar harmony lead box). The player sets the key and the scale by
// hand and picks an interval such as "a 3rd up"; the added voice stays in that
// key, so a 3rd up is four semitones on some notes and three on others.
//
// HOW. Four parts, all of which already existed somewhere in the rig:
//   1. AutocorrTracker (dcdsp_detail_pitchgear.h) hears which single note is
//      played, on its decimated copy of the mono sum. Its window is cut down to
//      what a drop-D low string needs (kLowestHz) instead of the 50 Hz floor
//      pitch correction uses, so a new note is heard sooner.
//   2. diatonicShift() below finds the note's step in the key and scale and
//      turns "N steps up" into semitones.
//   3. The shift GLIDES (kGlideSeconds) from one note's interval to the next;
//      the ratio is re-derived every sample, so nothing the shifter reads per
//      sample ever steps.
//   4. HarmonizerCore (dcdsp_harmonizer.h) in its low-latency mode (12 ms
//      window) is the shifter, one mono instance per voice, driven one frame
//      at a time with setShiftRatio(). Its splice search is widened to half a
//      drop-D period (kSearchFloorMs), without which a note under ~300 Hz came
//      back unshifted.
//
// LATENCY. The dry guitar is NEVER delayed: it is the input sample times
// (1 - mix), and latencySamples() is 0. Only the added voice is late, by the
// shifter's pipeline (wetLatencySamples(), ~19 ms at 48 kHz) plus, on a NEW note, the
// time the tracker needs to lock. Until it locks the voice keeps the last
// interval rather than muting or guessing; before the very first note it is
// silent.
//
// LIMITS. Single notes only: a chord has no one period, the tracker is not
// confident, and the voice simply keeps its last interval. The hardware units
// behave the same way.
#pragma once

#ifndef DCDSP_PRIMITIVES_H
#include "dcdsp_primitives.h"
#endif
#include "dcdsp_detail_pitchgear.h"
#include "dcdsp_harmonizer.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace dcdsp {

struct DiatonicHarmParams {
    float key       = 0.0f;   // 0 = C .. 11 = B
    float scale     = 0.0f;   // index into DiatonicHarmCore::kScales
    float interval  = 5.0f;   // index into kIntervalSteps (5 = a 3rd up)
    float interval2 = 0.0f;   // 0 = second voice off, else 1 + index into kIntervalSteps
    float level     = 1.0f;   // voice 1 level [0 .. 1]
    float level2    = 0.8f;   // voice 2 level [0 .. 1]
    float mix       = 0.5f;   // dry/harmony blend [0 .. 1]
};

namespace detail {

/// The interval picker, as SCALE STEPS. A 3rd is two steps up the scale, an
/// octave seven. Order matches the "interval" labels in PitchGear.cpp.
inline constexpr int kIntervalSteps[] = { -7, -5, -4, -3, -2, 2, 3, 4, 5, 7 };
inline constexpr int kIntervalCount = (int) (sizeof(kIntervalSteps) / sizeof(kIntervalSteps[0]));

/// Shift in semitones that puts a harmony `steps` scale steps away from the
/// played (whole) MIDI note, in `key` and scale `s`.
///
/// * Seven-note scales (major, natural and harmonic minor) count steps
///   exactly: in C major a 3rd up from C is E (+4) and from D is F (+3).
/// * A note OUTSIDE the scale takes the shift of the scale note just below it,
///   so in C major a C# gets C's shift (+4 for a 3rd up). The rule is simple
///   and predictable, and the harmony moves in parallel with the bend or
///   passing note that produced it.
/// * Chromatic has no key, so it uses the plain major/perfect sizes (3rd = 4,
///   4th = 5, 5th = 7, 6th = 9).
/// * Pentatonic and blues have no "3rd" in the same sense, so the harmony is
///   the scale note nearest to the step's average size (steps x 12/7).
/// * An octave is always exactly 12 semitones.
inline int diatonicShift(int note, Scale s, int key, int steps) {
    if (steps == 7) return 12;
    if (steps == -7) return -12;
    if (steps == 0) return 0;
    key = ((key % 12) + 12) % 12;
    const unsigned mask = scaleMask(s);

    int degrees[12];
    int count = 0;
    for (int pc = 0; pc < 12; ++pc)
        if ((mask & (1u << pc)) != 0u) degrees[count++] = pc;

    if (count == 12) {
        static constexpr int kMajorSizes[8] = { 0, 2, 4, 5, 7, 9, 11, 12 };
        const int a = std::min(std::abs(steps), 7);
        return steps > 0 ? kMajorSizes[a] : -kMajorSizes[a];
    }
    if (count != 7) {
        const float aim = (float) note + (float) steps * (12.0f / 7.0f);
        return (int) snapToScale(aim, s, key) - note;
    }

    const int pc = (((note - key) % 12) + 12) % 12;
    int d = 0;                                       // the scale note at or below
    for (int i = 0; i < count; ++i)
        if (degrees[i] <= pc) d = i;
    const int t = d + steps;
    const int octave = (t >= 0) ? t / count : -((-t + count - 1) / count);
    const int idx = t - octave * count;
    return degrees[idx] + 12 * octave - degrees[d];
}

} // namespace detail

class DiatonicHarmCore {
public:
    static constexpr int kVoices = 2;
    /// The scale picker, in label order. Harmonic minor exists for this pedal;
    /// the rest are the pitch-correction pedal's scales.
    static constexpr detail::Scale kScales[] = {
        detail::Scale::Major, detail::Scale::Minor, detail::Scale::HarmonicMinor,
        detail::Scale::Pentatonic, detail::Scale::Blues, detail::Scale::Chromatic };
    static constexpr int kScaleCount = (int) (sizeof(kScales) / sizeof(kScales[0]));
    /// Lowest note the tracker listens for: drop D (73.4 Hz) with a little room.
    /// This is what sets the tracker's window, and so how soon a new note is
    /// heard.
    static constexpr double kLowestHz = 70.0;
    /// The shifter's splice search, either side: half a period of kLowestHz.
    /// The low-latency mode's own +/-1.5 ms cannot find a period-aligned
    /// splice under about 300 Hz and hands the note back unshifted; this costs
    /// ~5.5 ms of the voice's delay and nothing on the dry path.
    static constexpr double kSearchFloorMs = 500.0 / kLowestHz;
    /// The glide from one note's interval to the next.
    static constexpr float kGlideSeconds = 0.015f;
    /// Two analyses in a row must agree on the note before the interval
    /// follows it, so the blur between two notes is never harmonised.
    static constexpr int kLockHops = 2;

    void prepare(double sampleRate, int maxBlockSize, int numChannels) {
        sr_ = (sampleRate > 0.0) ? sampleRate : 48000.0;
        nch_ = std::min(std::max(numChannels, 1), kMaxChannels);
        maxBlock_ = (maxBlockSize > 0) ? maxBlockSize : 4096;

        tracker_.prepare(sr_, kLowestHz);
        for (auto& v : voice_) {
            // Wet only, low-latency geometry, unity until a note is locked.
            HarmonizerParams hp;
            hp.semitones = 0.0f;
            hp.mix = 1.0f;
            hp.lowLatency = 1.0f;
            v.setParams(hp);
            v.setSearchFloorMs(kSearchFloorMs);
            v.prepare(sr_, 1, 1);
        }
        for (int k = 0; k < kVoices; ++k) {
            shift_[(std::size_t) k].reset(sr_, kGlideSeconds);
            gain_[(std::size_t) k].reset(sr_, kRampSeconds);
        }
        mix_.reset(sr_, kRampSeconds);
        applyDerived();
        mix_.snapToTarget();
        reset();
    }

    void reset() {
        tracker_.reset();
        for (auto& v : voice_) v.reset();
        for (int k = 0; k < kVoices; ++k) {
            shift_[(std::size_t) k].setCurrentAndTarget(0.0f);
            gain_[(std::size_t) k].setCurrentAndTarget(0.0f);
        }
        locked_ = false;
        lockedNote_ = 0;
        candidate_ = -1;
        candidateHops_ = 0;
        lastAnalysis_ = tracker_.analysisCount();
    }

    void setParams(const DiatonicHarmParams& p) {
        p_ = p;
        applyDerived();
    }

    /// 0: the dry guitar is not delayed at all. The voice's own lag is a
    /// property of the added voice, not latency the chain could compensate.
    int latencySamples() const { return 0; }

    // ---- test surfaces ----------------------------------------------------
    /// The shifter's pipeline delay: how late the added voice is behind the
    /// note it harmonises, once the interval is known.
    int wetLatencySamples() const { return voice_[0].latencySamples(); }
    /// The tracker's analysis lag, the other half of a new note's wait.
    int trackerLagSamples() const { return tracker_.analysisLagSamples(); }
    bool locked() const { return locked_; }
    int lockedNote() const { return lockedNote_; }
    /// The shift in force right now (mid-glide), and where it is heading.
    float shiftSemitones(int v) const { return shift_[(std::size_t) clampVoice(v)].current(); }
    float targetSemitones(int v) const { return shift_[(std::size_t) clampVoice(v)].target(); }
    bool voiceRingsCoverGeometry() const {
        for (const auto& v : voice_)
            if (!v.ringsCoverGeometry()) return false;
        return true;
    }
    long long voiceAnalysisLag(int v) const { return voice_[(std::size_t) clampVoice(v)].analysisLagForTest(); }
    int voiceInputRing(int v) const { return voice_[(std::size_t) clampVoice(v)].inputRingSamplesForTest(); }

    void process(float* const* channels, int numChannels, int numFrames) {
        if (channels == nullptr || numChannels <= 0 || numFrames <= 0) return;
        if (numFrames > maxBlock_) return;   // oversized: skipped WHOLE
        const int nch = std::min(numChannels, nch_);
        const float invN = 1.0f / (float) nch;

        for (int i = 0; i < numFrames; ++i) {
            float mono = 0.0f;
            for (int c = 0; c < nch; ++c) {
                float* buf = channels[c];
                if (buf == nullptr) continue;
                float x = buf[i];
                if (!std::isfinite(x)) { x = 0.0f; buf[i] = 0.0f; }
                mono += x;
            }
            mono *= invN;

            tracker_.process(mono);
            if (tracker_.analysisCount() != lastAnalysis_) {
                lastAnalysis_ = tracker_.analysisCount();
                onAnalysis();
            }

            float wet = 0.0f;
            for (int k = 0; k < kVoices; ++k) {
                const float semis = shift_[(std::size_t) k].next();
                const float g = gain_[(std::size_t) k].next();
                voice_[(std::size_t) k].setShiftRatio(std::exp2(semis * (1.0f / 12.0f)));
                float v = mono;
                float* vp = &v;
                voice_[(std::size_t) k].process(&vp, 1, 1);
                if (!std::isfinite(v)) v = 0.0f;
                wet += g * v;
            }
            wet = std::max(-8.0f, std::min(8.0f, wet));

            const float mix = mix_.next();
            for (int c = 0; c < nch; ++c) {
                float* buf = channels[c];
                if (buf == nullptr) continue;
                float out = (1.0f - mix) * buf[i] + mix * wet;
                if (!std::isfinite(out)) out = 0.0f;
                buf[i] = std::max(-16.0f, std::min(16.0f, out));
            }
        }
    }

private:
    static int clampVoice(int v) { return std::min(std::max(v, 0), kVoices - 1); }

    /// One tracker answer. A note only takes over after kLockHops answers in a
    /// row agree on it; anything else (silence, a chord, the smear between two
    /// notes) HOLDS the interval already in force.
    void onAnalysis() {
        const float f = tracker_.frequencyHz();
        if (!tracker_.confident() || !(f > 1.0f)) { candidateHops_ = 0; return; }
        const int note = (int) std::lround(detail::freqToMidi(f));
        if (note == candidate_) ++candidateHops_;
        else { candidate_ = note; candidateHops_ = 1; }
        if (candidateHops_ < kLockHops) return;
        if (locked_ && note == lockedNote_) return;
        lockedNote_ = note;
        const bool first = !locked_;
        locked_ = true;
        retarget(first);
    }

    /// Aim both voices at the locked note's intervals. `snap` lands the shift
    /// at once; that is only allowed while the voice is silent.
    void retarget(bool snap) {
        if (!locked_) return;
        for (int k = 0; k < kVoices; ++k) {
            const int steps = steps_[(std::size_t) k];
            const bool on = (k == 0) || steps != 0;
            const float semis = on
                ? (float) detail::diatonicShift(lockedNote_, scale_, key_, steps)
                : shift_[(std::size_t) k].target();
            SmoothedValue& s = shift_[(std::size_t) k];
            SmoothedValue& g = gain_[(std::size_t) k];
            const bool silent = g.current() <= 0.0f && !g.isRamping();
            if (snap || silent) s.setCurrentAndTarget(semis);
            else if (semis != s.target()) s.setTarget(semis);
            const float level = on ? level_[(std::size_t) k] : 0.0f;
            if (level != g.target()) g.setTarget(level);
        }
    }

    void applyDerived() {
        key_ = (int) std::lround(detail::clampf(p_.key, 0.0f, 11.0f, 0.0f));
        const int s = (int) std::lround(detail::clampf(p_.scale, 0.0f, (float) (kScaleCount - 1), 0.0f));
        scale_ = kScales[s];
        const int i1 = (int) std::lround(detail::clampf(p_.interval, 0.0f, (float) (detail::kIntervalCount - 1), 5.0f));
        const int i2 = (int) std::lround(detail::clampf(p_.interval2, 0.0f, (float) detail::kIntervalCount, 0.0f));
        steps_[0] = detail::kIntervalSteps[i1];
        steps_[1] = (i2 == 0) ? 0 : detail::kIntervalSteps[i2 - 1];
        level_[0] = detail::clampf(p_.level, 0.0f, 1.0f, 1.0f);
        level_[1] = detail::clampf(p_.level2, 0.0f, 1.0f, 0.8f);
        mix_.setTarget(detail::clampf(p_.mix, 0.0f, 1.0f, 0.5f));
        retarget(false);
    }

    static constexpr int kMaxChannels = 8;
    static constexpr float kRampSeconds = 0.010f;

    DiatonicHarmParams p_{};
    double sr_ = 48000.0;
    int nch_ = 2;
    int maxBlock_ = 4096;

    detail::Scale scale_ = detail::Scale::Major;
    int key_ = 0;
    std::array<int, kVoices> steps_{ { 2, 0 } };
    std::array<float, kVoices> level_{ { 1.0f, 0.8f } };

    bool locked_ = false;
    int lockedNote_ = 0;
    int candidate_ = -1;
    int candidateHops_ = 0;
    long long lastAnalysis_ = 0;

    detail::AutocorrTracker tracker_;
    std::array<HarmonizerCore, kVoices> voice_{};
    std::array<SmoothedValue, kVoices> shift_{}, gain_{};
    SmoothedValue mix_;
};

} // namespace dcdsp
