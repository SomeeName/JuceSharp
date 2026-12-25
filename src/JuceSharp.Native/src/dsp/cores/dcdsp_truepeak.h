// dcdsp_truepeak.h — TruePeakDetector: 4x oversampled peak detection for the
// two look-ahead limiters (src/MasterLimiter.h on the master bus, LimiterCore
// in dcdsp_limiter.h on the rig). DotCharter #1813.
//
// WHY. A limiter that only looks at the samples holds SAMPLE peaks. The
// waveform a DAC or a lossy encoder rebuilds from those samples swings higher
// between them: a sine at a quarter of the rate whose samples straddle the crest
// peaks 3 dB above its loudest sample. Measured on the Rocksmith mix (#1808) the
// song into a -0.4 dBFS ceiling reached about +1.6 dBTP, and a tone on its
// -1.7 dBFS ceiling about -1.2 dBTP.
//
// WHAT. Each frame, the detector returns the largest magnitude of the sample
// K = kLatency frames ago AND of the three points a quarter, a half and three
// quarters of a sample after it, interpolated with a Kaiser-windowed sinc
// (16 taps per phase, beta 6): the 4x estimate ITU-R BS.1770 uses for dBTP.
// On its own that grid reads a tone low when its crest falls between two grid
// points: 0.11 dB at 12 kHz, 0.3 dB at 20 kHz (48 kHz rate). So the loudest
// grid point is refined with a parabola through it and its two neighbours,
// which brings a tone up to 18 kHz within ~0.01 dB and 20 kHz within ~0.08 dB.
// Content right at the rate's Nyquist still crests unseen; a released song
// has none (it is band-limited to about 20 kHz), and no short interpolator,
// BS.1770's own included, sees it either.
//
// THE DELAY IS THE POINT TO GET RIGHT. The interpolation needs K samples after
// the point it estimates, so the peak it reports belongs to the frame pushed K
// frames earlier. A limiter using it must see that peak before the sample
// reaches its output, i.e. its look-ahead must be longer than K, and its attack
// has K fewer samples to land in. Both callers say how they account for it.
//
// Real-time safe: prepare() allocates the history; push()/advance()/reset() do
// not allocate, lock or call a transcendental.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
  #include <emmintrin.h>
  #define DCDSP_TRUEPEAK_SSE2 1
#endif

namespace dcdsp {

class TruePeakDetector {
public:
    static constexpr int kHalfTaps = 8;
    static constexpr int kTaps     = 2 * kHalfTaps;
    /// Frames between a sample being pushed and its peak being reported.
    static constexpr int kLatency  = kHalfTaps;

    /// Control thread. Sizes the history; nothing below it allocates.
    void prepare(int numChannels) {
        nch_ = numChannels > 0 ? numChannels : 1;
        hist_.assign((size_t) nch_ * (size_t) (2 * kTaps), 0.0f);
        prevLast_.assign((size_t) nch_, 0.0f);
        pos_ = 0;
        buildCoefficients();
    }

    void reset() noexcept {
        std::fill(hist_.begin(), hist_.end(), 0.0f);
        std::fill(prevLast_.begin(), prevLast_.end(), 0.0f);
        pos_ = 0;
    }

    int preparedChannels() const noexcept { return hist_.empty() ? 0 : nch_; }

    /// Pushes this frame's sample for one channel and returns that channel's
    /// true peak for the interval starting kLatency frames ago. Call advance()
    /// once after every channel of the frame has been pushed. A channel at or
    /// past the prepared count reads as 0.
    float push(int ch, float x) noexcept {
        if (ch < 0 || ch >= nch_ || hist_.empty()) return 0.0f;
        float* h = hist_.data() + (size_t) ch * (size_t) (2 * kTaps);
        // Doubled ring: every sample is written twice, so the last kTaps
        // samples are always one contiguous run, oldest first, at h + pos_ + 1.
        h[pos_] = x;
        h[pos_ + kTaps] = x;
        const float* w = h + pos_ + 1;

        // g[0] is the grid point a quarter sample BEFORE the interval (the
        // previous frame's last phase), g[1..4] the interval's own four, g[5]
        // the next sample.
        float g[6];
        g[0] = prevLast_[(size_t) ch];
        g[1] = w[kHalfTaps - 1];
        for (int p = 0; p < 3; ++p) {
            const float* c = coef_.data() + (size_t) p * (size_t) kTaps;
            g[2 + p] = sumTaps(c, w);
        }
        g[5] = w[kHalfTaps];
        prevLast_[(size_t) ch] = g[4];
        return loudest(g);
    }

    void advance() noexcept { if (++pos_ >= kTaps) pos_ = 0; }

    // --- The same for up to kMaxRun frames at once -------------------------
    // One channel after the other, then advanceRun(n) once. The peaks and the
    // state left behind have the bits of n push() calls.

    static constexpr int kMaxRun = 64;

    /// peaks[i] is what push(ch, x[i]) would return.
    void pushRun(int ch, const float* x, int n, float* peaks) noexcept {
        if (ch < 0 || ch >= nch_ || hist_.empty()) {
            std::fill(peaks, peaks + n, 0.0f);
            return;
        }
        float run[kTaps - 1 + kMaxRun];
        const float* w = loadRun(ch, x, n, run);

        // phase[p][i] = the point (p + 1) / 4 after the centre sample of frame i.
        float phase[3][kMaxRun];
        for (int p = 0; p < 3; ++p) {
            const float* c = coef_.data() + (size_t) p * (size_t) kTaps;
            int i = 0;
#ifdef DCDSP_TRUEPEAK_SSE2
            // Four frames side by side. Each lane adds its taps in push()'s order.
            for (; i + 4 <= n; i += 4) {
                __m128 acc = _mm_setzero_ps();
                for (int t = 0; t < kTaps; ++t)
                    acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(c[t]), _mm_loadu_ps(w + i + t)));
                _mm_storeu_ps(phase[p] + i, acc);
            }
#endif
            for (; i < n; ++i) phase[p][i] = sumTaps(c, w + i);
        }

        float before = prevLast_[(size_t) ch];
        for (int i = 0; i < n; ++i) {
            const float g[6] = { before, w[i + kHalfTaps - 1], phase[0][i], phase[1][i], phase[2][i],
                                 w[i + kHalfTaps] };
            before = phase[2][i];
            peaks[i] = loudest(g);
        }
        prevLast_[(size_t) ch] = before;
        storeRun(ch, x, n);
    }

    /// True when no peak of these frames can reach `level`, judged by the
    /// loudest sample alone. Changes nothing. False for a NaN or infinity.
    bool staysBelow(int ch, const float* x, int n, float level) const noexcept {
        if (ch < 0 || ch >= nch_ || hist_.empty()) return true;   // push() reads it as 0
        const float* h = hist_.data() + (size_t) ch * (size_t) (2 * kTaps) + pos_ + 1;
        // Compared as bits: std::max on floats may lose a NaN.
        const std::uint32_t bits = std::max({ loudestBits(x, n), loudestBits(h, kTaps - 1),
                                              loudestBits(&prevLast_[(size_t) ch], 1) });
        float loud;
        std::memcpy(&loud, &bits, sizeof loud);
        return loud * reach_ < level;   // false for a NaN
    }

    /// pushRun without the peaks, for frames that staysBelow() cleared.
    void skipRun(int ch, const float* x, int n) noexcept {
        if (ch < 0 || ch >= nch_ || hist_.empty() || n <= 0) return;
        float run[kTaps - 1 + kMaxRun];
        const float* w = loadRun(ch, x, n, run);
        prevLast_[(size_t) ch] = sumTaps(coef_.data() + 2 * (size_t) kTaps, w + n - 1);
        storeRun(ch, x, n);
    }

    void advanceRun(int n) noexcept { pos_ = (pos_ + n) % kTaps; }

private:
    static float sumTaps(const float* c, const float* w) noexcept {
        float acc = 0.0f;
        for (int i = 0; i < kTaps; ++i) acc += c[i] * w[i];
        return acc;
    }

    /// The run with the kTaps - 1 samples before it: frame i's window starts at i.
    const float* loadRun(int ch, const float* x, int n, float* run) const noexcept {
        const float* h = hist_.data() + (size_t) ch * (size_t) (2 * kTaps);
        std::copy_n(h + pos_ + 1, kTaps - 1, run);
        std::copy_n(x, n, run + kTaps - 1);
        return run;
    }

    void storeRun(int ch, const float* x, int n) noexcept {
        float* h = hist_.data() + (size_t) ch * (size_t) (2 * kTaps);
        for (int i = std::max(0, n - kTaps); i < n; ++i) {
            const int at = (pos_ + i) % kTaps;
            h[at] = h[at + kTaps] = x[i];
        }
    }

    /// The bits of the largest magnitude. As whole numbers they sort like the
    /// magnitudes, with infinity and NaN above everything else.
    static std::uint32_t loudestBits(const float* x, int n) noexcept {
        int i = 0;
        std::uint32_t loud = 0;
#ifdef DCDSP_TRUEPEAK_SSE2
        const __m128i magnitude = _mm_set1_epi32(0x7fffffff);
        __m128i most = _mm_setzero_si128();
        for (; i + 4 <= n; i += 4) {
            const __m128i v = _mm_and_si128(_mm_castps_si128(_mm_loadu_ps(x + i)), magnitude);
            const __m128i more = _mm_cmpgt_epi32(v, most);
            most = _mm_or_si128(_mm_and_si128(more, v), _mm_andnot_si128(more, most));
        }
        alignas(16) std::uint32_t lanes[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(lanes), most);
        for (const auto v : lanes) loud = std::max(loud, v);
#endif
        for (; i < n; ++i) {
            std::uint32_t v;
            std::memcpy(&v, x + i, sizeof v);
            loud = std::max(loud, v & 0x7fffffffu);
        }
        return loud;
    }

    /// The crest around the loudest of the interval's own grid points g[1..4].
    static float loudest(const float* g) noexcept {
        int best = 1;
        for (int j = 2; j <= 4; ++j)
            if (std::fabs(g[j]) > std::fabs(g[best])) best = j;
        return refine(g[best - 1], g[best], g[best + 1]);
    }

    /// The crest of the parabola through three neighbouring grid points, when
    /// the middle one is a local maximum of the waveform's magnitude;
    /// otherwise just the middle one (the crest then lies in a neighbouring
    /// interval, which reports it itself). The vertex then sits within half a
    /// grid step, so the correction is bounded.
    static float refine(float y0, float y1, float y2) noexcept {
        if (y1 < 0.0f) { y0 = -y0; y1 = -y1; y2 = -y2; }
        if (! (y1 >= y0 && y1 >= y2)) return y1;
        const float d = y0 - 2.0f * y1 + y2;
        if (! (d < 0.0f)) return y1;
        const float diff = y0 - y2;
        const float crest = y1 - diff * diff / (8.0f * d);
        return std::isfinite(crest) ? crest : y1;
    }

    /// Phase p (1..3) estimates the point p/4 of a sample after the centre
    /// sample w[K-1]; tap i sits at offset u = K - 1 - i + p/4 from it. Each
    /// phase is normalised to unity gain at DC.
    void buildCoefficients() {
        const double pi = 3.14159265358979323846;
        const double beta = 6.0;
        const double i0Beta = besselI0(beta);
        double most = 1.0;
        for (int p = 1; p <= 3; ++p) {
            const double f = (double) p / 4.0;
            double sum = 0.0;
            std::array<double, kTaps> c{};
            for (int i = 0; i < kTaps; ++i) {
                const double u = (double) (kHalfTaps - 1 - i) + f;
                const double sinc = std::sin(pi * u) / (pi * u);
                const double r = u / (double) kHalfTaps;
                const double win = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0Beta;
                c[(size_t) i] = sinc * win;
                sum += c[(size_t) i];
            }
            for (int i = 0; i < kTaps; ++i)
                coef_[(size_t) (p - 1) * (size_t) kTaps + (size_t) i] = (float) (c[(size_t) i] / sum);
            double reach = 0.0;
            for (int i = 0; i < kTaps; ++i) reach += std::fabs(c[(size_t) i] / sum);
            most = std::max(most, reach);
        }
        // A grid point is at most `most` times the loudest sample. The parabola
        // adds at most half of that: its crest is y1 + (y0 - y2)^2 / (8 (2 y1 - y0 - y2)),
        // and with y1 on top |y0 - y2| <= 2 y1 - y0 - y2 <= 4 grid points. The
        // last factor is for rounding.
        reach_ = (float) (most * 1.5 * 1.001);
    }

    static double besselI0(double x) {
        double term = 1.0, sum = 1.0;
        const double q = x * x / 4.0;
        for (int k = 1; k < 40; ++k) {
            term *= q / ((double) k * (double) k);
            sum += term;
            if (term < sum * 1e-12) break;
        }
        return sum;
    }

    std::array<float, 3 * kTaps> coef_{};
    float reach_ = 4.0f;   // the highest peak samples of at most 1.0 can give
    std::vector<float> hist_;
    std::vector<float> prevLast_;
    int nch_ = 1;
    int pos_ = 0;
};

} // namespace dcdsp
