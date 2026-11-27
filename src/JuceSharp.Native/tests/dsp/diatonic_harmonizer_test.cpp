// Diatonic harmonizer (DotCharter #1082): the core in dcdsp_diatonicharm.h,
// header-only, no device, no JUCE.
//
//  1. The interval table: every degree of a major, a natural minor and a
//     harmonic minor key, notes outside the key, and the scales without seven
//     notes.
//  2. The same claims as AUDIO: a sine on each degree of C major and A minor
//     comes out shifted by the right number of semitones.
//  3. Between two notes the shift glides, and until the tracker locks onto the
//     new note the old interval is held.
//  4. The dry guitar has zero added delay; the added voice's delay is
//     measured and printed.
//  5. Every knob at both ends gives finite, bounded output; a second sample
//     rate and an oversized block behave.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "dsp/cores/dcdsp_diatonicharm.h"

namespace {

int failures = 0;
void check(bool ok, const std::string& what)
{
    std::printf("%s %s\n", ok ? "  ok  " : "FAIL  ", what.c_str());
    if (! ok) ++failures;
}
constexpr double kPi = 3.14159265358979323846;
const char* const kNames[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

double midiHz(double m) { return 440.0 * std::pow(2.0, (m - 69.0) / 12.0); }

// Hann-windowed DFT magnitude at one frequency.
double tone(const std::vector<float>& x, double hz, double sr, size_t start, size_t n)
{
    double re = 0.0, im = 0.0, ws = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * (double) i / (double) n);
        const double a = 2.0 * kPi * hz * (double) i / sr;
        re += x[start + i] * w * std::cos(a);
        im -= x[start + i] * w * std::sin(a);
        ws += w;
    }
    return 2.0 * std::sqrt(re * re + im * im) / ws;
}

using dcdsp::DiatonicHarmCore;
using dcdsp::DiatonicHarmParams;
using dcdsp::detail::Scale;
using dcdsp::detail::diatonicShift;

// Scale picker indices (DiatonicHarmCore::kScales order).
constexpr float kMajor = 0.0f, kNaturalMinor = 1.0f, kHarmonicMinor = 2.0f, kChromatic = 5.0f;
// Interval picker indices (detail::kIntervalSteps order).
constexpr float kThirdUp = 5.0f;

/// Mono block renderer with a stimulus that is a function of the absolute
/// sample index; returns everything that came out.
template <class Stim>
std::vector<float> render(DiatonicHarmCore& core, Stim stim, size_t total, int block = 256)
{
    std::vector<float> out(total);
    std::vector<float> buf((size_t) block);
    for (size_t s = 0; s < total; s += (size_t) block) {
        const int n = (int) std::min((size_t) block, total - s);
        for (int i = 0; i < n; ++i) buf[(size_t) i] = stim(s + (size_t) i);
        float* ch[1] = { buf.data() };
        core.process(ch, 1, n);
        std::copy(buf.begin(), buf.begin() + n, out.begin() + (std::ptrdiff_t) s);
    }
    return out;
}

/// A guitar-ish note: fundamental plus two harmonics.
auto note(double hz, double sr, float amp = 0.3f)
{
    return [hz, sr, amp](size_t i) {
        const double p = 2.0 * kPi * hz * (double) i / sr;
        return (float) (amp * (0.8 * std::sin(p) + 0.15 * std::sin(2.0 * p) + 0.05 * std::sin(3.0 * p)));
    };
}

// ---------------------------------------------------------------------------
// 1. The table.
// ---------------------------------------------------------------------------
void intervalTable()
{
    // C major, a 3rd up from each degree: C-E 4, D-F 3, E-G 3, F-A 4, G-B 4,
    // A-C 3, B-D 3.
    const int major3rd[7] = { 4, 3, 3, 4, 4, 3, 3 };
    const int majorPc[7] = { 0, 2, 4, 5, 7, 9, 11 };
    for (int d = 0; d < 7; ++d) {
        const int got = diatonicShift(60 + majorPc[d], Scale::Major, 0, 2);
        check(got == major3rd[d], std::string("C major, 3rd up from ") + kNames[majorPc[d]]
              + ": " + std::to_string(got) + " semitones, want " + std::to_string(major3rd[d]));
    }
    // A natural minor (key 9): A-C 3, B-D 3, C-E 4, D-F 3, E-G 3, F-A 4, G-B 4.
    const int minor3rd[7] = { 3, 3, 4, 3, 3, 4, 4 };
    const int minorPc[7] = { 9, 11, 0, 2, 4, 5, 7 };
    for (int d = 0; d < 7; ++d) {
        const int got = diatonicShift(57 + ((minorPc[d] - 9 + 12) % 12), Scale::Minor, 9, 2);
        check(got == minor3rd[d], std::string("A minor, 3rd up from ") + kNames[minorPc[d]]
              + ": " + std::to_string(got) + " semitones, want " + std::to_string(minor3rd[d]));
    }
    // A harmonic minor: the raised 7th changes E-G into E-G# and G#-B is a
    // minor 3rd.
    check(diatonicShift(64, Scale::HarmonicMinor, 9, 2) == 4, "A harmonic minor, 3rd up from E is G# (+4)");
    check(diatonicShift(68, Scale::HarmonicMinor, 9, 2) == 3, "A harmonic minor, 3rd up from G# is B (+3)");
    check(diatonicShift(62, Scale::HarmonicMinor, 9, -2) == -3, "A harmonic minor, 3rd down from D is B (-3)");

    // Other intervals, both directions.
    check(diatonicShift(71, Scale::Major, 0, 4) == 6, "C major, 5th up from B is F (+6)");
    check(diatonicShift(62, Scale::Major, 0, 4) == 7, "C major, 5th up from D is A (+7)");
    check(diatonicShift(64, Scale::Major, 0, -2) == -4, "C major, 3rd down from E is C (-4)");
    check(diatonicShift(65, Scale::Major, 0, -2) == -3, "C major, 3rd down from F is D (-3)");
    check(diatonicShift(65, Scale::Major, 0, 3) == 6, "C major, 4th up from F is B (+6)");
    check(diatonicShift(64, Scale::Major, 0, 5) == 8, "C major, 6th up from E is C (+8)");
    check(diatonicShift(60, Scale::Major, 0, -5) == -8, "C major, 6th down from C is E (-8)");
    check(diatonicShift(61, Scale::Major, 0, 7) == 12 && diatonicShift(61, Scale::Major, 0, -7) == -12,
          "an octave is always 12 semitones");
    check(diatonicShift(48, Scale::Major, 7, 2) == 4 && diatonicShift(59, Scale::Major, 7, 2) == 3
          && diatonicShift(50, Scale::Major, 7, 2) == 4,
          "G major (key 7), 3rd up: C-E +4, B-D +3, D-F# +4");

    // Out of key: the scale note just below decides, so C# moves like C.
    check(diatonicShift(61, Scale::Major, 0, 2) == 4, "C major, out-of-key C# takes C's 3rd (+4)");
    check(diatonicShift(70, Scale::Major, 0, 2) == 3, "C major, out-of-key A# takes A's 3rd (+3)");
    // Every out-of-key note in every key gets an interval within one semitone
    // of the musical size (a 3rd is 3 or 4).
    bool allSane = true;
    for (int key = 0; key < 12; ++key)
        for (int n = 48; n < 72; ++n) {
            const int s3 = diatonicShift(n, Scale::Major, key, 2);
            const int s5 = diatonicShift(n, Scale::Minor, key, 4);
            allSane = allSane && (s3 == 3 || s3 == 4) && (s5 >= 6 && s5 <= 8);
        }
    check(allSane, "every note in every key gets a 3rd of 3-4 and a 5th of 6-8 semitones");

    // Chromatic uses the major/perfect sizes; pentatonic and blues land on a
    // scale note.
    check(diatonicShift(61, Scale::Chromatic, 0, 2) == 4 && diatonicShift(61, Scale::Chromatic, 0, 4) == 7
          && diatonicShift(61, Scale::Chromatic, 0, -5) == -9,
          "chromatic: 3rd 4, 5th 7, 6th down -9");
    bool inScale = true;
    for (int n = 48; n < 72; ++n)
        for (Scale s : { Scale::Pentatonic, Scale::Blues })
            for (int steps : { -5, -4, -3, -2, 2, 3, 4, 5 }) {
                const int t = n + diatonicShift(n, s, 4, steps);
                const int pc = ((t - 4) % 12 + 12) % 12;
                inScale = inScale && (dcdsp::detail::scaleMask(s) & (1u << pc)) != 0u && t != n
                          && ((steps > 0) == (t > n));
            }
    check(inScale, "pentatonic/blues: every harmony is a scale note on the right side of the played one");
}

// ---------------------------------------------------------------------------
// 2. As audio.
// ---------------------------------------------------------------------------
bool degreeComesOutShifted(double sr, float scaleIndex, int key, int midi, int wantSemis, const char* label)
{
    DiatonicHarmCore core;
    DiatonicHarmParams p;
    p.key = (float) key; p.scale = scaleIndex; p.interval = kThirdUp; p.mix = 1.0f; p.level = 1.0f;
    core.setParams(p);
    core.prepare(sr, 256, 1);
    // A whole second is measured so the Hann main lobe (+/-2 Hz) stays
    // narrower than a semitone even on a drop-D low string (4.4 Hz).
    const size_t total = (size_t) (sr * 1.4);
    const auto out = render(core, note(midiHz(midi), sr), total);

    const size_t n = (size_t) (sr * 1.0);
    const size_t start = total - n;
    const double want = tone(out, midiHz(midi + wantSemis), sr, start, n);
    const double below = tone(out, midiHz(midi + wantSemis - 1), sr, start, n);
    const double above = tone(out, midiHz(midi + wantSemis + 1), sr, start, n);
    const bool ok = core.locked() && core.lockedNote() == midi
                    && core.targetSemitones(0) == (float) wantSemis
                    && want > 0.05 && want > 8.0 * below && want > 8.0 * above;
    if (! ok) {
        double e = 0.0;
        for (size_t i = start; i < total; ++i) e += (double) out[i] * out[i];
        std::printf("      %s: locked %d note %d target %.1f, |want| %.4f, -1: %.4f, +1: %.4f, rms %.4f\n",
                    label, core.locked() ? 1 : 0, core.lockedNote(), core.targetSemitones(0), want, below, above,
                    std::sqrt(e / (double) n));
    }
    return ok;
}

void degreesAsAudio()
{
    const int majorPc[7] = { 0, 2, 4, 5, 7, 9, 11 };
    const int major3rd[7] = { 4, 3, 3, 4, 4, 3, 3 };
    for (int d = 0; d < 7; ++d) {
        const int midi = 60 + majorPc[d];
        const std::string label = std::string("C major audio: ") + kNames[majorPc[d]] + "4 3rd up";
        check(degreeComesOutShifted(48000.0, kMajor, 0, midi, major3rd[d], label.c_str()),
              label + " comes out " + std::to_string(major3rd[d]) + " semitones higher");
    }
    const int minorOffsets[7] = { 0, 2, 3, 5, 7, 8, 10 };   // from A3
    const int minor3rd[7] = { 3, 3, 4, 3, 3, 4, 4 };
    for (int d = 0; d < 7; ++d) {
        const int midi = 57 + minorOffsets[d];
        const std::string label = std::string("A minor audio: ") + kNames[midi % 12] + " 3rd up";
        check(degreeComesOutShifted(48000.0, kNaturalMinor, 9, midi, minor3rd[d], label.c_str()),
              label + " comes out " + std::to_string(minor3rd[d]) + " semitones higher");
    }
    check(degreeComesOutShifted(48000.0, kHarmonicMinor, 9, 64, 4, "A harmonic minor audio: E3 3rd up"),
          "A harmonic minor audio: E comes out a major 3rd higher (G#)");
    check(degreeComesOutShifted(48000.0, kMajor, 0, 61, 4, "C major audio: out-of-key C#"),
          "C major audio: an out-of-key C# comes out 4 semitones higher, like C");
    // The low string: drop D's open note is inside the shortened tracker.
    check(degreeComesOutShifted(48000.0, kMajor, 2, 38, 4, "D major audio: drop-D open D2"),
          "D major audio: a drop-D open D2 (73 Hz) is tracked and comes out a major 3rd higher");
    for (int m : { 40, 45, 50 }) {
        const std::string label = std::string("chromatic audio: low ") + kNames[m % 12] + std::to_string(m / 12 - 1);
        check(degreeComesOutShifted(48000.0, kChromatic, 0, m, 4, label.c_str()), label + " comes out a major 3rd higher");
    }
    // A second rate: everything the rate owns is re-derived.
    check(degreeComesOutShifted(96000.0, kMajor, 0, 62, 3, "C major audio @ 96 kHz: D4"),
          "at 96 kHz, D4 in C major still comes out 3 semitones higher");
}

// ---------------------------------------------------------------------------
// 3. Between notes: hold, then glide.
// ---------------------------------------------------------------------------
void glideBetweenNotes()
{
    const double sr = 48000.0;
    DiatonicHarmCore core;
    DiatonicHarmParams p;
    p.key = 0.0f; p.scale = kMajor; p.interval = kThirdUp; p.mix = 1.0f;
    core.setParams(p);
    core.prepare(sr, 1, 1);

    // A4 (3rd up = +3) for 0.5 s, then C5 (3rd up = +4), phase-continuous.
    const size_t change = (size_t) (sr * 0.5), total = (size_t) (sr * 1.0);
    double phase = 0.0;
    std::vector<float> shift(total);
    bool lockedAtChange = false;
    float atChange = 0.0f;
    for (size_t i = 0; i < total; ++i) {
        const double hz = i < change ? midiHz(69) : midiHz(72);
        phase += 2.0 * kPi * hz / sr;
        float x = (float) (0.3 * std::sin(phase));
        float* ch[1] = { &x };
        core.process(ch, 1, 1);
        shift[i] = core.shiftSemitones(0);
        if (i == change) { lockedAtChange = core.locked(); atChange = shift[i]; }
    }
    check(lockedAtChange && atChange == 3.0f, "A4 in C major settles on +3 before the note changes");
    check(core.lockedNote() == 72 && shift[total - 1] == 4.0f, "C5 in C major ends on +4");

    // Held: the first 10 ms after the change (well inside the tracker's lag)
    // still use the old interval exactly.
    bool held = true;
    for (size_t i = change; i < change + (size_t) (sr * 0.010); ++i) held = held && shift[i] == 3.0f;
    check(held, "the old interval is held until the tracker locks onto the new note");

    // Glided: no sample-to-sample step larger than one glide's increment, and
    // the move took about kGlideSeconds rather than one sample.
    const double glideSamples = DiatonicHarmCore::kGlideSeconds * sr;
    double maxStep = 0.0;
    size_t first = 0, last = 0;
    for (size_t i = change; i < total; ++i) {
        const double d = std::fabs((double) shift[i] - (double) shift[i - 1]);
        maxStep = std::max(maxStep, d);
        if (d > 0.0) { if (first == 0) first = i; last = i; }
    }
    std::printf("      glide: %zu samples (%.1f ms), largest step %.6f semitones, lock %.1f ms after the change\n",
                last - first + 1, 1000.0 * (double) (last - first + 1) / sr, maxStep,
                1000.0 * (double) (first - change) / sr);
    check(first > change, "the shift moved after the note changed");
    check(maxStep <= 1.0 / glideSamples * 1.1, "the shift never steps: largest per-sample move is one glide increment");
    check((double) (last - first + 1) >= glideSamples * 0.9, "the glide takes the full kGlideSeconds");
    check((double) (first - change) < sr * 0.060, "the new note's interval is found within 60 ms");
}

// ---------------------------------------------------------------------------
// 4. Latency.
// ---------------------------------------------------------------------------
void dryHasNoDelay()
{
    const double sr = 48000.0;
    // mix 0: bit-identical to the input.
    {
        DiatonicHarmCore core;
        DiatonicHarmParams p; p.mix = 0.0f;
        core.setParams(p);
        core.prepare(sr, 256, 1);
        auto stim = [](size_t i) { return (float) (0.3 * std::sin(0.031 * (double) i) + (i == 9000 ? 0.5 : 0.0)); };
        const auto out = render(core, stim, 24000);
        bool same = true;
        for (size_t i = 0; i < out.size(); ++i) same = same && out[i] == stim(i);
        check(same, "mix 0 is the input, sample for sample");
        check(core.latencySamples() == 0, "the core reports zero latency");
    }
    // mix 0.5 with both voices at level 0: exactly half the input, on the same
    // sample, while the tracker and both shifters run.
    {
        DiatonicHarmCore core;
        DiatonicHarmParams p; p.mix = 0.5f; p.level = 0.0f; p.level2 = 0.0f; p.interval2 = 8.0f;
        core.setParams(p);
        core.prepare(sr, 256, 1);
        auto stim = note(220.0, sr);
        const auto out = render(core, stim, 48000);
        bool half = true;
        for (size_t i = 0; i < out.size(); ++i) half = half && out[i] == 0.5f * stim(i);
        check(core.locked() && half, "with the voices silent the dry half is the input with no delay at all");
    }
}

void measureWetDelay()
{
    const double sr = 48000.0;
    DiatonicHarmCore core;
    DiatonicHarmParams p; p.key = 9.0f; p.scale = kNaturalMinor; p.interval = kThirdUp; p.mix = 1.0f;
    core.setParams(p);
    core.prepare(sr, 128, 1);

    // A3 for 0.5 s (first note: the voice waits for the lock), 0.5 s of
    // silence (the interval is held), then A3 again from a zero crossing.
    const double hz = midiHz(57);
    const size_t on1 = 4800, off1 = on1 + 24000, on2 = off1 + 24000, total = on2 + 24000;
    auto stim = [&](size_t i) -> float {
        if (i >= on1 && i < off1) return (float) (0.3 * std::sin(2.0 * kPi * hz * (double) (i - on1) / sr));
        if (i >= on2) return (float) (0.3 * std::sin(2.0 * kPi * hz * (double) (i - on2) / sr));
        return 0.0f;
    };
    const auto out = render(core, stim, total, 128);
    auto onsetAfter = [&](size_t from) {
        for (size_t i = from; i < out.size(); ++i)
            if (std::fabs(out[i]) > 0.03f) return i;
        return out.size();
    };
    const size_t firstWet = onsetAfter(on1);
    // The rest after the first note must have died away before the second.
    float restPeak = 0.0f;
    for (size_t i = off1 + 4800; i < on2; ++i) restPeak = std::max(restPeak, std::fabs(out[i]));
    const size_t secondWet = onsetAfter(on2);

    const double firstMs = 1000.0 * (double) (firstWet - on1) / sr;
    const double heldMs = 1000.0 * (double) (secondWet - on2) / sr;
    const double pipelineMs = 1000.0 * core.wetLatencySamples() / sr;
    std::printf("      added voice delay: %.1f ms on a held interval (shifter pipeline %.1f ms = %d samples), "
                "%.1f ms on the very first note (tracker lag %.1f ms)\n",
                heldMs, pipelineMs, core.wetLatencySamples(), firstMs, 1000.0 * core.trackerLagSamples() / sr);
    check(restPeak < 0.01f, "the voice is quiet between the notes");
    check(core.locked() && core.targetSemitones(0) == 3.0f, "the interval was held through the silence");
    check(heldMs <= pipelineMs + 1.0, "on a held interval the voice is no later than the shifter's pipeline");
    check(heldMs > 1.0, "the added voice IS delayed (the measurement is not of the dry path)");
    check(firstMs < 60.0, "the very first note's harmony arrives within 60 ms");
}

// ---------------------------------------------------------------------------
// 5. Robustness.
// ---------------------------------------------------------------------------
void knobExtremes()
{
    const double sr = 48000.0;
    struct Range { float DiatonicHarmParams::* field; float lo, hi; const char* name; };
    const Range ranges[] = {
        { &DiatonicHarmParams::key, 0.0f, 11.0f, "key" },
        { &DiatonicHarmParams::scale, 0.0f, 5.0f, "scale" },
        { &DiatonicHarmParams::interval, 0.0f, 9.0f, "interval" },
        { &DiatonicHarmParams::interval2, 0.0f, 10.0f, "interval2" },
        { &DiatonicHarmParams::level, 0.0f, 1.0f, "level" },
        { &DiatonicHarmParams::level2, 0.0f, 1.0f, "level2" },
        { &DiatonicHarmParams::mix, 0.0f, 1.0f, "mix" },
    };
    // A loud note with a pick-like noise burst on top, changing note twice.
    auto stim = [sr](size_t i) {
        const double hz = i < 12000 ? 82.4 : (i < 24000 ? 1318.5 : 196.0);
        unsigned h = (unsigned) i * 2654435761u;
        const float noise = (i % 12000) < 200 ? (float) ((h >> 8) & 0xFFFF) / 32768.0f - 1.0f : 0.0f;
        return (float) (0.95 * std::sin(2.0 * kPi * hz * (double) i / sr)) + noise;
    };
    bool allOk = true;
    std::string worst;
    for (int mode = 0; mode < 3; ++mode) {
        for (const auto& r : ranges) {
            for (int end = 0; end < 2; ++end) {
                DiatonicHarmParams p;
                if (mode == 1) for (const auto& q : ranges) p.*(q.field) = q.lo;
                if (mode == 2) for (const auto& q : ranges) p.*(q.field) = q.hi;
                p.*(r.field) = end ? r.hi : r.lo;
                DiatonicHarmCore core;
                core.setParams(p);
                core.prepare(sr, 512, 2);
                std::vector<float> l(512), rr(512);
                bool ok = true;
                for (size_t s = 0; s < 36000; s += 512) {
                    for (size_t i = 0; i < 512; ++i) l[i] = rr[i] = stim(s + i);
                    float* ch[2] = { l.data(), rr.data() };
                    core.process(ch, 2, 512);
                    for (size_t i = 0; i < 512; ++i)
                        ok = ok && std::isfinite(l[i]) && std::isfinite(rr[i]) && std::fabs(l[i]) <= 16.0f;
                }
                if (! ok) { allOk = false; worst = std::string(r.name) + (end ? " max" : " min"); }
            }
        }
    }
    check(allOk, "every knob at both ends (alone, with all others at min, with all at max) gives finite output"
                 + (worst.empty() ? std::string() : " - failed at " + worst));

    // NaN params land on a sane value and the pedal keeps working.
    {
        DiatonicHarmParams p;
        p.key = p.scale = p.interval = p.interval2 = p.level = p.level2 = p.mix = std::nanf("");
        DiatonicHarmCore core;
        core.setParams(p);
        core.prepare(sr, 256, 1);
        const auto out = render(core, note(220.0, sr), 24000);
        double e = 0.0;
        bool fin = true;
        for (float v : out) { e += (double) v * v; fin = fin && std::isfinite(v); }
        check(fin && e > 1.0, "NaN in every param still gives a working, finite pedal");
    }
}

void oversizedBlockAndShifterRings()
{
    const double sr = 48000.0;
    DiatonicHarmCore core;
    DiatonicHarmParams p; p.mix = 1.0f; p.interval2 = 10.0f;
    core.setParams(p);
    core.prepare(sr, 256, 1);
    std::vector<float> big(512, 0.25f);
    float* ch[1] = { big.data() };
    core.process(ch, 1, 512);
    bool untouched = true;
    for (float v : big) untouched = untouched && v == 0.25f;
    check(untouched, "a block over maxBlock is skipped whole");

    // Many note changes, both voices gliding: the shifters' analysis never
    // leaves their input rings.
    const int notes[] = { 40, 52, 64, 59, 47, 71, 45, 57, 69, 62 };
    long long lagMin = 1LL << 62, lagMax = -(1LL << 62);
    std::vector<float> buf(256);
    double phase = 0.0;
    for (int k = 0; k < 40; ++k) {
        const double hz = midiHz(notes[k % 10]);
        for (int b = 0; b < 40; ++b) {
            for (auto& s : buf) { phase += 2.0 * kPi * hz / sr; s = (float) (0.3 * std::sin(phase)); }
            float* c1[1] = { buf.data() };
            core.process(c1, 1, 256);
            for (int v = 0; v < 2; ++v) {
                lagMin = std::min(lagMin, core.voiceAnalysisLag(v));
                lagMax = std::max(lagMax, core.voiceAnalysisLag(v));
            }
        }
    }
    std::printf("      shifter analysis lag across 40 note changes: [%lld, %lld], ring %d\n",
                lagMin, lagMax, core.voiceInputRing(0));
    check(lagMin >= 0 && lagMax <= core.voiceInputRing(0) && core.voiceRingsCoverGeometry(),
          "gliding shifts keep both shifters' analysis inside their input rings");
}

void trackerGeometry()
{
    dcdsp::detail::AutocorrTracker standard, shortened;
    standard.prepare(48000.0);
    shortened.prepare(48000.0, DiatonicHarmCore::kLowestHz);
    std::printf("      tracker window: %d decimated samples (lag %.1f ms) for pitch correction, %d (lag %.1f ms) here\n",
                standard.windowSamples(), 1000.0 * standard.analysisLagSamples() / 48000.0,
                shortened.windowSamples(), 1000.0 * shortened.analysisLagSamples() / 48000.0);
    check(standard.windowSamples() == dcdsp::detail::AutocorrTracker::kWindow,
          "the default tracker geometry (pitch correction's) is unchanged");
    check(shortened.windowSamples() < standard.windowSamples()
          && shortened.analysisLagSamples() < standard.analysisLagSamples(),
          "the harmonizer's tracker listens to a shorter window");
}

} // namespace

int main()
{
    intervalTable();
    degreesAsAudio();
    glideBetweenNotes();
    dryHasNoDelay();
    measureWetDelay();
    knobExtremes();
    oversizedBlockAndShifterRings();
    trackerGeometry();
    std::printf("%s (%d failure%s)\n", failures == 0 ? "PASS" : "FAIL", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
