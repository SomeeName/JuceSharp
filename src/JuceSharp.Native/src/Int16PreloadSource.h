#pragma once

// A preloaded song held as 16-bit PCM instead of float32 (DotCharter #411).
//
// TransportSource used to keep the whole decoded song in a
// juce::AudioBuffer<float> at the DEVICE rate and play it through
// juce::MemoryAudioSource: ~10.6 MB per stereo minute at 44.1 kHz, ~11.5 MB at
// 48 kHz -- 83-147 MB per song in the owner's logs, and the same again for
// every stem. This holds the same samples as int16 with one per-source scale,
// which is HALF that, and converts back to float in the callback.
//
// Precision. The scale is the smallest that fits the buffer's own peaks, and
// never smaller than 1/32768, which is the step JUCE's own 16-bit readers
// decode with. So a 16-bit file that was NOT rate-converted round-trips
// BIT-EXACT (the PSARC pipeline hands over 16-bit WAV), and anything else --
// a 44.1 -> 48 kHz conversion, a 24-bit FLAC, a Vorbis decode -- is rounded to
// the nearest step: error <= half a step, i.e. -96 dBFS for a source that
// peaks at or below full scale. A source that peaks ABOVE full scale (Vorbis
// overs, resampler overshoot) gets a coarser step instead of clipping.
//
// Quiet songs and most stems are packed without loss a few seconds later, while
// they may already play (PreloadPacker.h). The callback then unpacks blocks of 256
// frames, and the samples are the same ones.
//
// Real-time contract: getNextAudioBlock is a multiply-copy loop over memory
// that was filled on the load thread -- no allocation, no lock, no I/O, the
// same properties juce::MemoryAudioSource had, which is what keeps the
// preloaded path off the JUCE read-ahead lock (see
// TransportSource::wireReaderToTransport). Its block semantics are a copy of
// juce::MemoryAudioSource's (channel mapping, end-of-data clearing, position
// arithmetic) so swapping the storage changes nothing a listener can time.

#include "PreloadedSamples.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#if defined(_M_X64) || defined(__x86_64__)
 #include <emmintrin.h>
 #define DCPRELOAD_SSE2 1
#endif

namespace dotcharter
{

/// Rounds n samples to int16 at `step`: nearest, ties to even, clamped to the
/// int16 range. A NaN becomes 0.
inline void quantiseToInt16(const float* src, int16_t* dst, int n, float step) noexcept
{
    const double inv = 1.0 / (double) step;
    int i = 0;
#ifdef DCPRELOAD_SSE2
    // The scalar loop below with the same double product and the same rounding.
    // min and max keep a NaN because it is their second argument.
    const __m128d scale = _mm_set1_pd(inv);
    const __m128d lo = _mm_set1_pd(-32768.0), hi = _mm_set1_pd(32767.0);
    const auto round2 = [&](__m128 twoFloats) noexcept
    {
        const __m128d q = _mm_mul_pd(_mm_cvtps_pd(twoFloats), scale);
        return _mm_cvtpd_epi32(_mm_min_pd(hi, _mm_max_pd(lo, q)));
    };
    const auto round4 = [&](const float* p) noexcept
    {
        const __m128 v = _mm_loadu_ps(p);
        const __m128i r = _mm_unpacklo_epi64(round2(v), round2(_mm_movehl_ps(v, v)));
        // Keep the low 16 bits, like the scalar cast: a NaN rounds to
        // 0x80000000 and packing that directly would give -32768.
        return _mm_srai_epi32(_mm_slli_epi32(r, 16), 16);
    };
    for (; i + 8 <= n; i += 8)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                         _mm_packs_epi32(round4(src + i), round4(src + i + 4)));
#endif
    for (; i < n; ++i)
    {
        const double q = std::nearbyint((double) src[i] * inv);
        dst[i] = q == q ? (int16_t) std::clamp(q, -32768.0, 32767.0) : (int16_t) 0;
    }
}

class Int16PreloadSource final : public juce::PositionableAudioSource
{
public:
    /// Bytes this source holds for `frames` x `channels` -- what the engine's
    /// preload budget is charged.
    static constexpr int64_t bytesFor(int64_t frames, int channels) noexcept
    {
        return frames * (int64_t) channels * (int64_t) sizeof(int16_t);
    }

    /// The step a buffer with these extreme sample values is stored at:
    /// the smallest that keeps every sample inside int16, never below 1/32768.
    static float stepFor(float minSample, float maxSample) noexcept
    {
        const double base = 1.0 / 32768.0;
        double step = base;
        if (maxSample > 0.0f) step = std::max(step, (double) maxSample / 32767.0);
        if (minSample < 0.0f) step = std::max(step, (double) -minSample / 32768.0);
        return (float) step;
    }

    /// Load thread only. Quantises `source` into this object's own storage;
    /// the caller may free `source` as soon as this returns. Throws
    /// std::bad_alloc when the storage cannot be allocated.
    explicit Int16PreloadSource(const juce::AudioBuffer<float>& source)
        : Int16PreloadSource(source.getNumChannels(), source.getNumSamples(), 1.0f / 32768.0f)
    {
        float lo = 0.0f, hi = 0.0f;
        for (int ch = 0; ch < channels_; ++ch)
        {
            const auto range = juce::FloatVectorOperations::findMinAndMax(source.getReadPointer(ch), frames_);
            lo = std::min(lo, range.getStart());
            hi = std::max(hi, range.getEnd());
        }
        step_ = stepFor(lo, hi);
        for (int ch = 0; ch < channels_; ++ch)
            store(ch, 0, source.getReadPointer(ch), frames_);
    }

    /// Load thread only. Storage for samples that arrive in pieces (store()),
    /// held at `step` = stepFor(lowest, highest sample of the whole song).
    /// Every frame has to be stored before anything plays it. Throws
    /// std::bad_alloc.
    Int16PreloadSource(int channels, int frames, float step)
        : channels_(channels), frames_(frames), step_(step),
          samples_(std::make_shared<PreloadedSamples>(channels, frames))
    {
        block_.malloc((size_t) std::max(1, channels_) * PackedSamples::kBlockFrames);
        if (block_.get() == nullptr) throw std::bad_alloc();
        // Written here so that the callback isn't the first to touch it.
        block_.clear((size_t) std::max(1, channels_) * PackedSamples::kBlockFrames);
    }

    /// The callback must be done with this source. Never waits for the packer.
    ~Int16PreloadSource() override { samples_->drop(); }

    /// Quantises n samples of one channel from frame `first` on. Different
    /// ranges may be stored by different threads at the same time.
    void store(int ch, int first, const float* samples, int n) noexcept
    {
        quantiseToInt16(samples, samples_->plain(ch) + first, n, step_);
    }

    int     numChannels()   const noexcept { return channels_; }
    int     numFrames()     const noexcept { return frames_; }
    float   step()          const noexcept { return step_; }
    /// The samples, for the packer and the preload budget.
    const std::shared_ptr<PreloadedSamples>& samples() const noexcept { return samples_; }
    /// The decoded value of one stored sample (tests).
    float sampleAt(int ch, int frame) const
    {
        int16_t v = 0;
        samples_->copy(ch, frame, 1, &v);
        return (float) v * step_;
    }
    /// One channel's stored samples, numFrames() of them. Load thread only, before
    /// the packer gets them: the device-rate converter writes them out (ABI v43,
    /// DotCharter #435). Later use samples()->copy.
    const int16_t* channelSamples(int ch) const noexcept { return samples_->plain(ch); }

    /// A device-rate WAV (DeviceRateWav.h, ABI v43) stores the samples a
    /// preload quantised at `step`. JUCE's 16-bit reader decodes them as
    /// v / 32768, which this source re-quantises to v at 1/32768 bit-exactly;
    /// play them at the stored step instead, and the source holds exactly what
    /// the original open held. Load thread only, before the source is wired.
    /// False, and nothing changes, unless the samples are held at 1/32768.
    bool adoptStoredStep(float step) noexcept
    {
        if (step_ != 1.0f / 32768.0f || ! (step >= step_)) return false;
        step_ = step;
        return true;
    }

    // --- juce::PositionableAudioSource, mirroring juce::MemoryAudioSource --

    void prepareToPlay(int, double) override { position_ = 0; }
    void releaseResources() override {}

    void getNextAudioBlock(const juce::AudioSourceChannelInfo& info) override
    {
        if (frames_ == 0)
        {
            info.clearActiveBufferRegion();
            return;
        }

        auto& dst = *info.buffer;
        const int channels = std::min(dst.getNumChannels(), channels_);
        const int n = frames_;
        const int m = info.numSamples;
        const PreloadedSamples::Read read(*samples_);
        const auto* packed = read.packed();
        int max = 0, pos = 0;

        int i = position_;
        for (; i < n && pos < m; i += max)
        {
            max = std::min(m - pos, n - i);
            if (packed != nullptr) max = std::min(max, holdBlock(*packed, i));

            int ch = 0;
            for (; ch < channels; ++ch)
            {
                const int16_t* s = packed != nullptr
                    ? block_.get() + ch * PackedSamples::kBlockFrames + i % PackedSamples::kBlockFrames
                    : samples_->plain(ch) + i;
                float* d = dst.getWritePointer(ch, info.startSample + pos);
                for (int k = 0; k < max; ++k)
                    d[k] = (float) s[k] * step_;
            }
            for (; ch < dst.getNumChannels(); ++ch)
                dst.clear(ch, info.startSample + pos, max);

            pos += max;
        }

        if (pos < m)
            dst.clear(info.startSample + pos, m - pos);

        position_ = i;
    }

    void  setNextReadPosition(juce::int64 p) override { position_ = (int) p; }
    juce::int64 getNextReadPosition() const override { return position_; }
    juce::int64 getTotalLength() const override { return frames_; }
    bool  isLooping() const override { return false; }
    void  setLooping(bool) override {}

private:
    /// Unpacks the block of frame i, unless it is the one that is held. Returns
    /// how many frames follow in it.
    int holdBlock(const PackedSamples& packed, int i) noexcept
    {
        const int b = i / PackedSamples::kBlockFrames;
        if (b != blockHeld_) packed.unpack(b, block_.get());
        blockHeld_ = b;
        return (b + 1) * PackedSamples::kBlockFrames - i;
    }

    int                       channels_ = 0;
    int                       frames_   = 0;
    float                     step_     = 1.0f / 32768.0f;
    std::shared_ptr<PreloadedSamples> samples_;   ///< shared with the packer
    juce::HeapBlock<int16_t>  block_;       ///< callback only: block blockHeld_, unpacked
    int                       blockHeld_ = -1;
    int                       position_ = 0;

    JUCE_DECLARE_NON_COPYABLE(Int16PreloadSource)
};

} // namespace dotcharter
