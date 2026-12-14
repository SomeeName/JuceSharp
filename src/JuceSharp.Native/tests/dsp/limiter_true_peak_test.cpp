// Both look-ahead limiters hold TRUE peaks (DotCharter #1813): the master bus
// limiter (src/MasterLimiter.h) at the Rocksmith mix's song ceiling, and the
// rig's `limiter` module core (dcdsp_limiter.h) at its tone ceiling. Each is
// fed clips whose waveform peaks BETWEEN the samples, and the output's true
// peak, measured with a 32x oversampled reference far finer than the 4x
// detector, must sit at or below the ceiling within 0.1 dB.
//
// A limiter that only watches the samples fails the first two clips by about
// 2.6 dB: their samples sit UNDER the ceiling while the waveform crosses it.
// Header-only, no engine and no device.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "MasterLimiter.h"
#include "dsp/cores/dcdsp_limiter.h"

namespace {

constexpr double kRate = 48000.0;
constexpr double kPi = 3.14159265358979323846;
constexpr double kToleranceDb = 0.1;

double toDb(double lin) { return 20.0 * std::log10(std::max(lin, 1e-12)); }

double besselI0(double x)
{
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 60; ++k)
    {
        term *= (x * x / 4.0) / ((double) k * (double) k);
        sum += term;
    }
    return sum;
}

/// Reference true peak: 32x oversampled, Kaiser-windowed sinc over +-64
/// samples (beta 10). Only the region from `from` on is measured, so the
/// limiter's start-up is not part of the answer.
double referenceTruePeak(const std::vector<float>& x, size_t from)
{
    constexpr int over = 32, half = 64;
    const double beta = 10.0, i0b = besselI0(beta);
    std::vector<double> taps((size_t) over * (size_t) (2 * half));
    for (int p = 0; p < over; ++p)
        for (int i = 0; i < 2 * half; ++i)
        {
            const double u = (double) (half - 1 - i) + (double) p / over;
            const double sinc = u == 0.0 ? 1.0 : std::sin(kPi * u) / (kPi * u);
            const double r = u / half;
            taps[(size_t) p * (2 * half) + (size_t) i] =
                sinc * besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0b;
        }
    double peak = 0.0;
    for (size_t c = std::max(from, (size_t) half); c + half < x.size(); ++c)
        for (int p = 0; p < over; ++p)
        {
            const double* t = taps.data() + (size_t) p * (2 * half);
            double acc = 0.0;
            for (int i = 0; i < 2 * half; ++i) acc += t[i] * x[c - half + 1 + (size_t) i];
            peak = std::max(peak, std::fabs(acc));
        }
    return peak;
}

double samplePeak(const std::vector<float>& x, size_t from)
{
    double peak = 0.0;
    for (size_t i = from; i < x.size(); ++i) peak = std::max(peak, (double) std::fabs(x[i]));
    return peak;
}

/// A sine at a quarter of the rate, phased so every sample sits at 1/sqrt(2)
/// of the crest: the waveform peaks exactly halfway between two samples.
std::vector<float> quarterRateSine(double amplitude, size_t n)
{
    std::vector<float> x(n);
    for (size_t i = 0; i < n; ++i)
        x[i] = (float) (amplitude * std::sin(kPi / 2.0 * (double) i + kPi / 4.0));
    return x;
}

/// Pink noise (Kellet's filter on a fixed LCG), band-limited to 20 kHz like
/// any released song and scaled to `rmsDb`: dense programme material with
/// inter-sample overs everywhere. The band limit matters: content right at
/// the rate's Nyquist crests between samples in a way no short interpolator,
/// the BS.1770 meter's included, can see.
std::vector<float> pinkNoise(double rmsDb, size_t n)
{
    std::vector<float> x(n);
    uint32_t s = 0x1813u;
    double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, sq = 0;
    for (size_t i = 0; i < n; ++i)
    {
        s = s * 1664525u + 1013904223u;
        const double w = ((double) (s >> 8) / 8388608.0) - 1.0;
        b0 = 0.99886 * b0 + w * 0.0555179; b1 = 0.99332 * b1 + w * 0.0750759;
        b2 = 0.96900 * b2 + w * 0.1538520; b3 = 0.86650 * b3 + w * 0.3104856;
        b4 = 0.55000 * b4 + w * 0.5329522; b5 = -0.7616 * b5 - w * 0.0168980;
        const double v = b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362;
        b6 = w * 0.115926;
        x[i] = (float) v;
    }
    // Linear-phase low-pass at 20 kHz: Kaiser-windowed sinc, 255 taps.
    constexpr int half = 127;
    const double fc = 20000.0 / kRate, beta = 10.0, i0b = besselI0(beta);
    std::vector<double> h(2 * half + 1);
    for (int i = -half; i <= half; ++i)
    {
        const double sinc = i == 0 ? 2.0 * fc : std::sin(2.0 * kPi * fc * i) / (kPi * i);
        const double r = (double) i / half;
        h[(size_t) (i + half)] = sinc * besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0b;
    }
    std::vector<float> y(n, 0.0f);
    for (size_t i = 0; i < n; ++i)
    {
        double acc = 0.0;
        for (int k = -half; k <= half; ++k)
        {
            const long long j = (long long) i + k;
            if (j >= 0 && j < (long long) n) acc += h[(size_t) (k + half)] * x[(size_t) j];
        }
        y[i] = (float) acc;
        sq += acc * acc;
    }
    x.swap(y);
    const double gain = std::pow(10.0, rmsDb / 20.0) / std::sqrt(sq / (double) n);
    for (auto& v : x) v = (float) (v * gain);
    return x;
}

/// Renders a mono clip through the master limiter as a stereo bus (the same
/// clip on both channels), in 256-frame blocks like a device callback.
std::vector<float> runMaster(const std::vector<float>& in, float ceilingDb, float releaseMs)
{
    dotcharter::MasterLimiter lim;
    lim.prepare(kRate, 2);
    std::vector<float> l(in), r(in);
    const float ceiling = std::pow(10.0f, ceilingDb / 20.0f);
    for (size_t at = 0; at < in.size(); at += 256)
    {
        const int n = (int) std::min<size_t>(256, in.size() - at);
        float* chans[2] = { l.data() + at, r.data() + at };
        lim.process(chans, 2, n, true, ceiling, releaseMs);
    }
    return l;
}

/// Renders a mono clip through the rig's limiter core with the Rocksmith mix's
/// tone-ceiling settings (RsToneLevelling: 80 ms release, 1 ms look-ahead).
std::vector<float> runRig(const std::vector<float>& in, float ceilingDb)
{
    dcdsp::LimiterCore lim;
    dcdsp::LimiterParams p;
    p.ceilingDb = ceilingDb;
    p.releaseMs = 80.0f;
    p.lookaheadMs = 1.0f;
    p.gainDb = 0.0f;
    lim.setParams(p);
    lim.prepare(kRate, 256, 1);
    std::vector<float> x(in);
    for (size_t at = 0; at < in.size(); at += 256)
    {
        float* chans[1] = { x.data() + at };
        lim.process(chans, 1, (int) std::min<size_t>(256, in.size() - at));
    }
    return x;
}

int failures = 0;

void check(const char* name, const std::vector<float>& in, const std::vector<float>& out, float ceilingDb)
{
    const size_t from = (size_t) (kRate * 0.25);
    const double inSp = toDb(samplePeak(in, from)), inTp = toDb(referenceTruePeak(in, from));
    const double outSp = toDb(samplePeak(out, from)), outTp = toDb(referenceTruePeak(out, from));
    const bool ok = outTp <= ceilingDb + kToleranceDb && outTp >= ceilingDb - 1.5;
    std::printf("%-44s ceiling %+.2f  in %+.2f dBFS / %+.2f dBTP  out %+.2f dBFS / %+.2f dBTP  %s\n",
                name, ceilingDb, inSp, inTp, outSp, outTp, ok ? "ok" : "FAIL");
    if (! ok) ++failures;
}

} // namespace

int main()
{
    const size_t n = (size_t) kRate; // 1 s
    const float song = -0.4f; // RocksmithMix.Limiter
    const float tone = -1.7f; // RsToneLoudnessPolicy.InGamePeakCeilingDbfs

    // Samples 0.5 dB under the ceiling, waveform 2.5 dB over it: a sample-peak
    // limiter does nothing at all here.
    const auto songSine = quarterRateSine(std::pow(10.0, (song + 2.5) / 20.0), n);
    check("master, fs/4 sine, samples under the ceiling", songSine, runMaster(songSine, song, 1.0f), song);
    const auto toneSine = quarterRateSine(std::pow(10.0, (tone + 2.5) / 20.0), n);
    check("rig, fs/4 sine, samples under the ceiling", toneSine, runRig(toneSine, tone), tone);

    // Driven 6 dB into the ceiling.
    const auto loudSine = quarterRateSine(std::pow(10.0, (song + 6.0) / 20.0), n);
    check("master, fs/4 sine, +6 dB into the ceiling", loudSine, runMaster(loudSine, song, 1.0f), song);
    check("rig, fs/4 sine, +6 dB into the ceiling", loudSine, runRig(loudSine, tone), tone);

    // Dense material: the song at bank +6 into the ceiling (#1808), at the
    // mix's 1 ms release and at the engine's 80 ms default.
    const auto pink = pinkNoise(-8.0 + 6.0, n);
    check("master, pink noise, 1 ms release", pink, runMaster(pink, song, 1.0f), song);
    check("master, pink noise, 80 ms release", pink, runMaster(pink, song, 80.0f), song);
    check("rig, pink noise", pink, runRig(pink, tone), tone);

    // Bursts out of silence: the gain has to fall all the way within the
    // look-ahead, minus the detector's delay, with nothing before to help it.
    std::vector<float> pinkBurst(n, 0.0f), sineBurst(n, 0.0f);
    const auto loudestSine = quarterRateSine(std::pow(10.0, (song + 12.0) / 20.0), n);
    for (size_t i = n / 2; i < n; ++i)
    {
        pinkBurst[i] = pink[i];
        sineBurst[i] = loudestSine[i];
    }
    check("master, pink burst out of silence", pinkBurst, runMaster(pinkBurst, song, 1.0f), song);
    check("master, fs/4 sine burst, +12 dB", sineBurst, runMaster(sineBurst, song, 1.0f), song);
    check("rig, pink burst out of silence", pinkBurst, runRig(pinkBurst, tone), tone);
    check("rig, fs/4 sine burst, +12 dB", sineBurst, runRig(sineBurst, tone), tone);

    if (failures > 0)
    {
        std::printf("limiter true peak: %d case(s) over the ceiling\n", failures);
        return 1;
    }
    std::printf("limiter true peak: all cases within %.1f dB of the ceiling\n", kToleranceDb);
    return 0;
}
