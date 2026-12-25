// The faster paths on the audio callback give the bits of the plain ones:
//   - two filter outputs at once (firDot2, FirConvolver::processPair)
//   - left and right computed once while they are the same (TwinChannels)
//   - the master limiter's runs of true peaks and its short way for quiet audio
//   - four correlation lags at once (selfCorr4)
// The plain path is one sample, one channel or one lag at a time. Header-only,
// no engine and no device.
#include "MasterLimiter.h"
#include "dsp/cores/dcdsp_acousticsim.h"
#include "dsp/cores/dcdsp_amp.h"
#include "dsp/cores/dcdsp_cab.h"
#include "dsp/cores/dcdsp_droptune.h"
#include "dsp/cores/dcdsp_rsamp.h"
#include "rsamp_synthetic_table.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#if defined(_MSC_VER) && defined(_DEBUG)
  #include <crtdbg.h>
#endif

using namespace dcdsp;

namespace {

int failures = 0;
void check(bool ok, const std::string& what)
{
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what.c_str());
}

long allocations = 0;
bool counting = false;
#if defined(_MSC_VER) && defined(_DEBUG)
int allocHook(int type, void*, size_t, int, long, const unsigned char*, int)
{
    if (counting && type != _HOOK_FREE) ++allocations;
    return 1;   // go on with the allocation
}
#endif

bool sameBits(const float* a, const float* b, int n) { return std::memcmp(a, b, (size_t) n * sizeof(float)) == 0; }

std::vector<float> noise(int n, uint32_t seed, float level = 1.0f)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(-level, level);
    std::vector<float> v((size_t) n);
    for (auto& x : v) x = d(rng);
    return v;
}

// --- the cab filter ------------------------------------------------------

void twoOutputsAtOnce()
{
    const auto a = noise(5000, 1), b = noise(5000, 2);
    std::vector<int> lengths(400);
    std::iota(lengths.begin(), lengths.end(), 0);
    for (int n : { 512, 1023, 2048, 4095, 4096 }) lengths.push_back(n);
    for (const int n : lengths)
    {
        float y0 = 0, y1 = 0;
        detail::firDot2(&a[3], &a[4], &b[1], n, y0, y1);
        const float one0 = detail::firDot(&a[3], &b[1], n), one1 = detail::firDot(&a[4], &b[1], n);
        check(sameBits(&y0, &one0, 1) && sameBits(&y1, &one1, 1), "firDot2 with " + std::to_string(n) + " taps");
    }
}

void pairsThroughTheRing()
{
    std::mt19937 rng(3);
    for (const int maxTaps : { 1, 2, 5, 37, 64 })
        for (const int taps : { 1, maxTaps / 2 + 1, maxTaps })
        {
            const auto rev = noise(maxTaps, 4), x = noise(2000, 5);
            detail::FirConvolver fir;
            fir.prepare(maxTaps);
            // The newest `taps` samples in plain memory, zeros before the start.
            std::vector<float> all((size_t) maxTaps, 0.0f);
            all.insert(all.end(), x.begin(), x.end());
            for (int i = 0; i < 1999;)
            {
                float y[2];
                const int n = 1 + (int) (rng() % 2);
                if (n == 2) fir.processPair(x[(size_t) i], x[(size_t) i + 1], rev.data(), taps, y[0], y[1]);
                else y[0] = fir.processSample(x[(size_t) i], rev.data(), taps);
                for (int k = 0; k < n; ++k, ++i)
                {
                    const float want = detail::firDot(&all[(size_t) (maxTaps + i - taps + 1)], rev.data(), taps);
                    check(sameBits(&y[k], &want, 1), "ring of " + std::to_string(maxTaps) + ", " + std::to_string(taps) + " taps");
                }
            }
        }
}

// --- left and right computed once -----------------------------------------

struct Stretch { int blocks; bool left, right, equal; float level; };

/// Runs one stereo core and two mono ones over the same blocks. `both` is the
/// core under test, `left` and `right` see one channel each and can share nothing.
template <typename Core, typename Setup>
void sameAsTwoMonoCores(const std::string& name, Setup&& setup)
{
    Core both, left, right;
    for (auto* c : { &both, &left, &right }) { c->prepare(48000.0, 512, c == &both ? 2 : 1); setup(*c, 0); }

    std::mt19937 rng(9);
    const auto src = noise(1 << 16, 10, 0.4f), other = noise(1 << 16, 11, 0.4f);
    const Stretch plan[] = { { 30, true, true, true, 1.0f }, { 20, true, true, false, 1.0f }, { 60, true, true, true, 1.0f },
                             { 10, true, true, true, 0.0f }, { 10, true, false, false, 1.0f }, { 40, true, true, true, 3.0f },
                             { 10, true, true, false, 0.1f }, { 10, true, true, true, 1.0f } };
    std::vector<float> l(512), r(512), ml(512), mr(512);
    int block = 0;
    bool ok = true;
    for (const auto& s : plan)
        for (int i = 0; i < s.blocks; ++i, ++block)
        {
            const int n = 1 + (int) (rng() % 512);
            const size_t at = rng() % (src.size() - 512);
            for (int k = 0; k < n; ++k)
            {
                l[(size_t) k] = s.level * src[at + (size_t) k];
                r[(size_t) k] = s.equal ? l[(size_t) k] : s.level * other[at + (size_t) k];
            }
            ml = l;
            mr = r;
            if (block % 25 == 24) for (auto* c : { &both, &left, &right }) setup(*c, block);
            float* x[2] = { s.left ? l.data() : nullptr, s.right ? r.data() : nullptr };
            float *a[1] = { ml.data() }, *b[1] = { mr.data() };
            counting = true;
            both.process(x, 2, n);
            counting = false;
            // The mono cores also have to run without a channel: their ramps go on.
            if (! s.right) b[0] = nullptr;
            left.process(a, 1, n);
            right.process(b, 1, n);
            ok = ok && sameBits(l.data(), ml.data(), n) && sameBits(r.data(), mr.data(), n);
        }
    check(ok, name + " differs from two mono cores");
}

void twinChannels()
{
    for (const int model : { 0, 5, 12 })
        sameAsTwoMonoCores<CabCore>("cab " + std::to_string(model), [model](CabCore& c, int block)
        {
            CabParams p;
            p.model = model;
            p.mix = block % 50 == 0 ? 1.0f : 0.6f;
            c.setParams(p);
        });
    sameAsTwoMonoCores<AcousticSimCore>("acousticsim", [](AcousticSimCore&, int) {});
    for (int v = 0; v < AmpCore::numVoicingsForTest(); ++v)
        sameAsTwoMonoCores<AmpCore>("amp " + std::to_string(v), [v](AmpCore& c, int block)
        {
            AmpParams p;
            p.voicing = v;
            p.gain = 0.4f + 0.1f * (float) (block % 4);
            p.bright = v % 2;
            c.setParams(p);
        });

    std::vector<int> rows((size_t) rsamp::kNumModels);
    std::iota(rows.begin(), rows.end(), 0);
    const auto table = rsamptest::makeTable(rows);
    rsamp::TableRegistry::instance().load(table.data(), table.size(), nullptr);
    for (int m = 0; m < rsamp::kNumModels; m += 7)
        // A model change resets the states in the middle of a block.
        sameAsTwoMonoCores<RsAmpCore>("rsamp " + std::to_string(m), [m](RsAmpCore& c, int block)
        {
            RsAmpParams p;
            p.model = (m + block / 25) % rsamp::kNumModels;
            p.knob[0] = 0.1f * (float) (block % 7);
            c.setParams(p);
        });
    rsamp::TableRegistry::instance().clear();
    check(allocations == 0, std::to_string(allocations) + " allocations while processing");
}

void cabChannelsPartAndRejoin()
{
    CabCore cab;
    cab.prepare(48000.0, 256, 2);
    cab.setParams(CabParams{});
    uint32_t seed = 12;
    const auto play = [&](bool equal)
    {
        auto l = noise(256, ++seed), r = equal ? l : noise(256, ++seed);
        float* ch[2] = { l.data(), r.data() };
        cab.process(ch, 2, 256);
    };
    play(true);
    check(cab.channelsAreTwinsForTest(), "equal channels are not shared");
    play(false);
    check(! cab.channelsAreTwinsForTest(), "different channels are shared");
    int blocks = 0;
    while (! cab.channelsAreTwinsForTest() && blocks < 2000) { play(true); ++blocks; }
    std::printf("cab channels are shared again after %d blocks\n", blocks);
    check(blocks >= 4096 / 256, "shared again before the convolution history was equal");
    check(blocks < 2000, "never shared again");
    play(false);
    cab.reset();
    play(true);
    check(cab.channelsAreTwinsForTest(), "a reset does not share the channels again");
}

// --- the master limiter ---------------------------------------------------

/// MasterLimiter::process before its runs: every frame through push(), the
/// sliding minimum by looking at the whole window.
struct PlainLimiter
{
    static constexpr int L = 48;
    static constexpr int kAttack = L - TruePeakDetector::kLatency + 1;
    TruePeakDetector tp;
    std::vector<float> line[2] = { std::vector<float>((size_t) L), std::vector<float>((size_t) L) };
    std::vector<float> window = std::vector<float>((size_t) (kAttack + 1), 1.0f), box = std::vector<float>((size_t) kAttack, 1.0f);
    float released = 1.0f;
    double sum = kAttack;
    size_t frame = 0;

    PlainLimiter() { tp.prepare(2); }

    void process(float* const* x, int n, float ceiling, float coef)
    {
        for (int i = 0; i < n; ++i, ++frame)
        {
            float peak = 0.0f;
            for (int c = 0; c < 2; ++c) if (x[c] != nullptr) peak = std::max(peak, tp.push(c, x[c][i]));
            tp.advance();
            const float target = std::isfinite(peak) && peak > ceiling ? ceiling / peak : 1.0f;
            if (target < released) released = target;
            else released += (target - released) * coef;
            if (target >= 1.0f && released > 0.9995f) released = 1.0f;
            window[frame % window.size()] = released;
            const float held = *std::min_element(window.begin(), window.end());
            float& slot = box[frame % box.size()];
            sum += (double) held - (double) slot;
            slot = held;
            float gain = std::min(1.0f, std::max(0.0f, (float) (sum / kAttack)));
            if (std::all_of(box.begin(), box.end(), [](float v) { return v >= 1.0f; })) { sum = kAttack; gain = 1.0f; }
            for (int c = 0; c < 2; ++c)
            {
                if (x[c] == nullptr) continue;
                float& cell = line[c][frame % L];
                float v = cell * gain;
                cell = x[c][i];
                if (v >  ceiling) v =  ceiling;
                if (v < -ceiling) v = -ceiling;
                x[c][i] = v;
            }
        }
    }
};

void limiterRuns()
{
    dotcharter::MasterLimiter limiter;
    limiter.prepare(48000.0, 2);
    PlainLimiter plain;
    std::mt19937 rng(21);
    const auto src = noise(1 << 16, 22);
    float left[512], right[512], wantLeft[512], wantRight[512];
    bool ok = true;
    for (int block = 0; block < 6000 && ok; ++block)
    {
        const int n = 1 + (int) (rng() % 512);
        const size_t at = rng() % (src.size() - 1024);
        // Long stretches: silence, quiet, just under the ceiling, loud, a mix.
        const int kind = block / 40 % 5;
        const float level = kind == 0 ? 0.0f : kind == 1 ? 0.2f : kind == 2 ? 0.93f : kind == 3 ? 3.0f
                          : (float) (rng() % 100) * 0.02f;
        for (int i = 0; i < n; ++i)
        {
            left[i] = wantLeft[i] = level * src[at + (size_t) i];
            right[i] = wantRight[i] = level * src[at + 512 + (size_t) i];
        }
        if (block == 3000) left[n / 2] = wantLeft[n / 2] = std::numeric_limits<float>::quiet_NaN();
        const bool mono = block / 700 % 2 == 1;   // the driver gave no right channel
        float* x[2] = { left, mono ? nullptr : right };
        float* w[2] = { wantLeft, mono ? nullptr : wantRight };
        limiter.process(x, 2, n, true, 0.966f, 80.0f);
        plain.process(w, n, 0.966f, 1.0f / (80.0f * 48000.0f * 0.001f));
        ok = sameBits(left, wantLeft, n) && sameBits(right, wantRight, n);
        check(ok, "limiter differs in block " + std::to_string(block) + ", level " + std::to_string(level));
    }
}

void quietIsReallyQuiet()
{
    TruePeakDetector tp;
    tp.prepare(1);
    std::mt19937 rng(31);
    float loudest = 0.0f;
    for (int round = 0; round < 200000; ++round)
    {
        // Full-scale signs are the worst case for an interpolator.
        const float x = (rng() & 1) ? 1.0f : -1.0f;
        loudest = std::max(loudest, tp.push(0, x));
        tp.advance();
    }
    const float x[4] = { 1.0f, -1.0f, 1.0f, -1.0f };
    check(! tp.staysBelow(0, x, 4, loudest), "a peak of " + std::to_string(loudest) + " was called impossible");
    const float silence[64] = {}, bad[4] = { 0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
    tp.reset();
    check(tp.staysBelow(0, silence, 64, 0.1f), "silence is not below the ceiling");
    check(! tp.staysBelow(0, bad, 4, 100.0f), "a NaN is below the ceiling");
}

// --- the drop-tune period search -------------------------------------------

void fourLagsAtOnce()
{
    auto window = noise(1000 + detail::kSelfCorrPad, 41);
    for (const bool silent : { false, true })
    {
        if (silent) std::fill(window.begin(), window.end(), 0.0f);
        for (const int step : { 1, 2 })
            for (const int stride : { 1, 4 })
                for (int lag = 3; lag < 600; lag += 5)
                {
                    float four[4];
                    detail::selfCorr4(window.data(), lag, step, 390, stride, four);
                    for (int k = 0; k < 4; ++k)
                    {
                        const float one = detail::selfCorr(window.data(), lag + k * step, 390, stride);
                        check(sameBits(&four[k], &one, 1), "correlation at lag " + std::to_string(lag + k * step));
                        if (silent) check(one == 0.0f, "silence correlates");
                    }
                }
    }
}

} // namespace

int main()
{
#if defined(_MSC_VER) && defined(_DEBUG)
    _CrtSetAllocHook(allocHook);
#endif
    twoOutputsAtOnce();
    pairsThroughTheRing();
    twinChannels();
    cabChannelsPartAndRejoin();
    limiterRuns();
    quietIsReallyQuiet();
    fourLagsAtOnce();
    if (failures == 0) std::printf("same_bits: all passed\n");
    return failures == 0 ? 0 : 1;
}
