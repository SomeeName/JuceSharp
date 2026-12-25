// dcdsp_selfcorr.h: how well a signal matches itself some samples earlier, for
// four lags at once. The drop-tune period search is made of this.
//
// Real-time safe: no state, no allocation, no lock.
#pragma once

#include <cmath>

#if defined(_M_X64) || defined(__x86_64__)
  #include <emmintrin.h>
  #define DCDSP_SELFCORR_SSE2 1
#endif

namespace dcdsp {
namespace detail {

/// Samples selfCorr4 may read past window[lag + 3 * lagStep + length - 1].
/// They never reach a score the caller asked for.
constexpr int kSelfCorrPad = 16;

/// The normalised correlation (at most 1) of window[0 .. length) with
/// window[lag ..), on every stride-th sample.
inline float selfCorr(const float* window, int lag, int length, int stride) {
    float dot = 0.f, ea = 0.f, eb = 0.f;
    for (int j = 0; j < length; j += stride) {
        const float a = window[j];
        const float b = window[lag + j];
        dot += a * b; ea += a * a; eb += b * b;
    }
    return dot / (std::sqrt(ea * eb) + 1e-9f);
}

/// scores[k] has the bits of selfCorr(window, lag + k * lagStep, length, stride).
/// lagStep is 1 or 2. Each lag has its own SIMD lane and adds in the old order.
inline void selfCorr4(const float* window, int lag, int lagStep, int length, int stride, float* scores) {
#ifdef DCDSP_SELFCORR_SSE2
    __m128 dot = _mm_setzero_ps(), ea = dot, eb = dot;
    for (int j = 0; j < length; j += stride) {
        const float* p = window + lag + j;
        const __m128 a = _mm_set1_ps(window[j]);
        const __m128 b = lagStep == 1
            ? _mm_loadu_ps(p)
            : _mm_shuffle_ps(_mm_loadu_ps(p), _mm_loadu_ps(p + 4), _MM_SHUFFLE(2, 0, 2, 0));
        dot = _mm_add_ps(dot, _mm_mul_ps(a, b));
        ea  = _mm_add_ps(ea,  _mm_mul_ps(a, a));
        eb  = _mm_add_ps(eb,  _mm_mul_ps(b, b));
    }
    _mm_storeu_ps(scores, _mm_div_ps(dot, _mm_add_ps(_mm_sqrt_ps(_mm_mul_ps(ea, eb)), _mm_set1_ps(1e-9f))));
#else
    for (int k = 0; k < 4; ++k) scores[k] = selfCorr(window, lag + k * lagStep, length, stride);
#endif
}

} // namespace detail
} // namespace dcdsp
