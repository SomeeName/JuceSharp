#pragma once

// 16-bit samples packed without loss, for songs held in memory.
//
// Stems are mostly quiet or silent, and 16 bits per sample are then too many.
// Blocks of 256 frames each use the smallest fixed number of bits that fits
// the block. What is stored is the difference to a prediction from up to three
// samples before, and for stereo left and right or left and the difference.
//
// The audio callback decodes, so a block takes the same bounded time for any
// content: no variable-length codes, no search, no allocation, no lock. Every
// block stands alone, so a seek is an index.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "dsp/cores/dcdsp_detail_fir.h"   // DCDSP_FIR_AVX2 and the check of the CPU

namespace dotcharter
{

class PackedSamples
{
public:
    static constexpr int kBlockFrames = 256;

    /// Makes one from plain samples, never on the audio thread.
    class Packer;

    int     channels() const noexcept { return channels_; }
    int     frames()   const noexcept { return frames_; }
    int64_t bytes()    const noexcept { return bytes_; }

    /// Unpacks block `b` into dst[channel * kBlockFrames + frame]. Any thread.
    void unpack(int b, int16_t* dst) const noexcept
    {
        const uint8_t* part = parts_[(size_t) (b / kPartBlocks)].get();
        uint32_t offset;
        std::memcpy(&offset, part + (size_t) (b % kPartBlocks) * sizeof offset, sizeof offset);
        const uint8_t* p = part + offset;
        const int n = framesIn(b);
        for (int c = 0; c < channels_; ++c)
        {
            int32_t x[kBlockFrames];
            const Head head = readHead(p);
            p = unpackChannel(p + sizeof(Head), head, n, x);
            int16_t* out = dst + c * kBlockFrames;
            if (head.side != 0)
            {
                const int16_t* left = dst;
                for (int i = 0; i < n; ++i) out[i] = (int16_t) (left[i] - x[i]);
            }
            else
                for (int i = 0; i < n; ++i) out[i] = (int16_t) x[i];
        }
    }

    int parts() const noexcept { return (int) parts_.size(); }

    /// Unpacks every block of one part and compares it with `plain`, the samples it
    /// was made from. `block` has room for one block of every channel.
    bool partIsSame(int part, const int16_t* plain, int16_t* block) const noexcept
    {
        const int blocks = (int) (((int64_t) frames_ + kBlockFrames - 1) / kBlockFrames);
        const int last = std::min(blocks, (part + 1) * kPartBlocks);
        for (int b = part * kPartBlocks; b < last; ++b)
        {
            unpack(b, block);
            for (int c = 0; c < channels_; ++c)
                if (std::memcmp(block + c * kBlockFrames, plain + (size_t) c * (size_t) frames_ + (size_t) b * kBlockFrames,
                                (size_t) framesIn(b) * sizeof(int16_t)) != 0) return false;
        }
        return true;
    }

private:
    friend struct PackedSamplesTestAccess;
    static constexpr int kMaxOrder = 3;
    static constexpr int kMaxWidth = 20;  ///< 17 bits for left minus right, one more for each order
    static constexpr size_t kPadding = 32;   ///< unpacking may read this far past the last block
    /// Blocks in one piece of memory, about a megabyte of plain samples.
    static constexpr int kPartBlocks = 512;

    /// Before each channel of a block. After it `order` samples as int32, then
    /// the differences of the others with `width` bits each.
    struct Head { uint8_t width, order, side, unused; };

    static Head readHead(const uint8_t* p) noexcept { Head h; std::memcpy(&h, p, sizeof h); return h; }

    int framesIn(int b) const noexcept { return std::min(kBlockFrames, frames_ - b * kBlockFrames); }

    static size_t packedBytes(int count, int width) noexcept { return ((size_t) count * (size_t) width + 31) / 32 * 4; }

    /// Reads `count` signed numbers of `w` bits. May read past them, up to
    /// kPadding bytes.
    static void unpackBits(const uint8_t* p, int w, int count, int32_t* x, int from) noexcept
    {
        size_t bit = (size_t) from * (size_t) w;
        for (int i = from; i < count; ++i, bit += (size_t) w)
        {
            uint64_t v;
            std::memcpy(&v, p + (bit >> 3), sizeof v);
            x[i] = (int32_t) ((int64_t) (v << (64 - w - (int) (bit & 7))) >> (64 - w));
        }
    }
    static void unpackBitsPlain(const uint8_t* p, int w, int count, int32_t* x) noexcept { unpackBits(p, w, count, x, 0); }

#ifdef DCDSP_FIR_AVX2
    /// Where the 8 numbers of a group are. Eight numbers of w bits are w bytes,
    /// so every group looks the same.
    struct Layout { alignas(32) uint8_t bytes[32]; alignas(32) int32_t shift[8]; int half; };
    struct Layouts
    {
        Layout of[kMaxWidth + 1] = {};
        Layouts() noexcept
        {
            for (int w = 1; w <= kMaxWidth; ++w)
            {
                auto& l = of[w];
                l.half = 4 * w / 8;
                for (int i = 0; i < 8; ++i)
                {
                    const int bit = i * w, at = bit / 8 - (i < 4 ? 0 : l.half);
                    for (int b = 0; b < 4; ++b) l.bytes[4 * i + b] = (uint8_t) (at + b);
                    l.shift[i] = 32 - w - bit % 8;
                }
            }
        }
    };

    DCDSP_FIR_TARGET_AVX2
    static void unpackBitsAvx2(const uint8_t* p, int w, int count, int32_t* x) noexcept
    {
        const Layout& l = kLayouts.of[w];
        const __m256i bytes = _mm256_load_si256(reinterpret_cast<const __m256i*>(l.bytes));
        const __m256i shift = _mm256_load_si256(reinterpret_cast<const __m256i*>(l.shift));
        const __m128i back = _mm_cvtsi32_si128(32 - w);
        int i = 0;
        for (const uint8_t* q = p; i + 8 <= count; i += 8, q += w)
        {
            const __m256i raw = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q))),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + l.half)), 1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(x + i),
                                _mm256_sra_epi32(_mm256_sllv_epi32(_mm256_shuffle_epi8(raw, bytes), shift), back));
        }
        unpackBits(p, w, count, x, i);
    }
    static inline const Layouts kLayouts;
    using UnpackFn = void (*)(const uint8_t*, int, int, int32_t*) noexcept;
    static inline const UnpackFn kUnpackBits = dcdsp::detail::firCpuHasAvx2() ? &unpackBitsAvx2 : &unpackBitsPlain;
#else
    static void kUnpackBits(const uint8_t* p, int w, int count, int32_t* x) noexcept { unpackBitsPlain(p, w, count, x); }
#endif

    static const uint8_t* unpackChannel(const uint8_t* p, Head head, int n, int32_t* x) noexcept
    {
        const int k = std::min<int>(head.order, n), w = head.width;
        std::memcpy(x, p, (size_t) k * sizeof(int32_t));
        p += (size_t) k * sizeof(int32_t);
        if (w == 0)
            std::fill(x + k, x + n, 0);
        else
            kUnpackBits(p, w, n - k, x + k);
        p += packedBytes(n - k, w);

        // Order 1 adds up the differences, order 2 the differences of those, and so on.
        if (n > k)
        {
            if (k == 1)
                for (int i = 1; i < n; ++i) x[i] += x[i - 1];
            else if (k == 2)
            {
                int32_t a = x[1], d = x[1] - x[0];
                for (int i = 2; i < n; ++i) { d += x[i]; a += d; x[i] = a; }
            }
            else if (k == 3)
            {
                int32_t a = x[2], d = x[2] - x[1], e = d - (x[1] - x[0]);
                for (int i = 3; i < n; ++i) { e += x[i]; d += e; a += d; x[i] = a; }
            }
        }
        return p;
    }

    int     channels_ = 0, frames_ = 0;
    int64_t bytes_ = 0;
    /// Each starts with the offset of every block in it.
    std::vector<std::unique_ptr<uint8_t[]>> parts_;
};

/// Packs one part per next(), so whoever calls it can stop or rest in between.
/// Throws std::bad_alloc.
class PackedSamples::Packer
{
public:
    /// `src` is planar with `frames` samples per channel and has to stay until finish().
    Packer(const int16_t* src, int channels, int frames)
        : src_(src), blocks_((int) (((int64_t) frames + kBlockFrames - 1) / kBlockFrames))
    {
        packed_.channels_ = channels;
        packed_.frames_   = frames;
        packed_.parts_.reserve((size_t) ((blocks_ + kPartBlocks - 1) / kPartBlocks));
    }

    bool    done()  const noexcept { return next_ >= blocks_; }
    int64_t bytes() const noexcept { return packed_.bytes_; }

    void next()
    {
        const int last = std::min(blocks_, next_ + kPartBlocks);
        const size_t head = (size_t) (last - next_) * sizeof(uint32_t);
        scratch_.assign(head, 0);
        for (int b = next_; b < last; ++b)
        {
            const auto offset = (uint32_t) scratch_.size();
            std::memcpy(scratch_.data() + (size_t) (b - next_) * sizeof offset, &offset, sizeof offset);
            packBlock(b);
        }
        scratch_.resize(scratch_.size() + kPadding);
        std::unique_ptr<uint8_t[]> part(new uint8_t[scratch_.size()]);
        std::memcpy(part.get(), scratch_.data(), scratch_.size());
        packed_.parts_.push_back(std::move(part));
        packed_.bytes_ += (int64_t) scratch_.size();
        next_ = last;
    }

    PackedSamples finish() noexcept { return std::move(packed_); }

private:
    void packBlock(int b)
    {
        const int frames = packed_.frames_, channels = packed_.channels_;
        const int at = b * kBlockFrames, n = std::min(kBlockFrames, frames - at);
        int32_t x[2][kBlockFrames], side[kBlockFrames];
        for (int c = 0; c < channels; ++c)
        {
            // Pairs of channels may store left and the difference.
            int32_t* v = x[c == 1 ? 1 : 0];
            const int16_t* s = src_ + (size_t) c * (size_t) frames + at;
            for (int i = 0; i < n; ++i) v[i] = s[i];
            Choice best = choose(v, n);
            const int32_t* chosen = v;
            bool useSide = false;
            if (channels == 2 && c == 1)
            {
                for (int i = 0; i < n; ++i) side[i] = x[0][i] - x[1][i];
                const Choice other = choose(side, n);
                if (other.bytes < best.bytes) { best = other; chosen = side; useSide = true; }
            }
            write(scratch_, chosen, n, best, useSide);
        }
    }

    struct Choice { int order = 0, width = 0; size_t bytes = 0; };

    /// r becomes the differences of order k, from those of order k - 1.
    static void difference(int32_t* r, int k, int n) noexcept
    {
        int32_t before[kBlockFrames];
        std::copy(r, r + n, before);
        for (int i = k; i < n; ++i) r[i] = before[i] - before[i - 1];
    }

    static int widthFor(const int32_t* r, int from, int n) noexcept
    {
        int32_t magnitude = 0, any = 0;
        for (int i = from; i < n; ++i)
        {
            magnitude |= r[i] ^ (r[i] >> 31);
            any       |= r[i];
        }
        if (any == 0) return 0;
        int w = 1;
        for (; magnitude != 0; magnitude >>= 1) ++w;
        return w;
    }

    static Choice choose(const int32_t* x, int n) noexcept
    {
        int32_t r[kBlockFrames];
        std::copy(x, x + n, r);
        Choice best;
        for (int k = 0; k <= std::min(kMaxOrder, n); ++k)
        {
            if (k > 0) difference(r, k, n);
            const int w = widthFor(r, k, n);
            const size_t bytes = (size_t) k * 4 + packedBytes(n - k, w);
            if (k == 0 || bytes < best.bytes) best = { k, w, bytes };
        }
        return best;
    }

    static void write(std::vector<uint8_t>& out, const int32_t* x, int n, Choice c, bool side)
    {
        const Head head{ (uint8_t) c.width, (uint8_t) c.order, (uint8_t) (side ? 1 : 0), 0 };
        const size_t at = out.size();
        out.resize(at + sizeof head + c.bytes);
        uint8_t* p = out.data() + at;
        std::memcpy(p, &head, sizeof head);
        std::memcpy(p + sizeof head, x, (size_t) c.order * 4);
        p += sizeof head + (size_t) c.order * 4;
        if (c.width == 0) return;

        int32_t r[kBlockFrames];
        std::copy(x, x + n, r);
        for (int k = 1; k <= c.order; ++k) difference(r, k, n);

        const uint64_t mask = (1ull << c.width) - 1;
        uint64_t acc = 0;
        int held = 0;
        for (int i = c.order; i < n; ++i)
        {
            acc |= ((uint64_t) (uint32_t) r[i] & mask) << held;
            held += c.width;
            if (held >= 32)
            {
                const auto low = (uint32_t) acc;
                std::memcpy(p, &low, 4);
                p += 4;
                acc >>= 32;
                held -= 32;
            }
        }
        if (held > 0) { const auto low = (uint32_t) acc; std::memcpy(p, &low, 4); }
    }

    const int16_t* const src_;
    const int            blocks_;
    int                  next_ = 0;
    PackedSamples        packed_;
    std::vector<uint8_t> scratch_;
};

} // namespace dotcharter
