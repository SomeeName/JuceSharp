// The piecewise preload decode (PreloadDecode.h) against the whole-song one it
// replaced, bit for bit. namespace old_way is that code as it was: read all as
// float, convert one output frame at a time, quantise one sample at a time.
//
// Formats: WAV (16, 24 bit, float), FLAC and Ogg Vorbis. MP3 needs Windows
// Media and has no writer here; the managed MP3 tests cover it.

#include "PreloadDecode.h"
#include "PreloadPacker.h"
#include "wem/WemVorbisDecoder.h"
#include "wem/WemVorbisEncoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace dotcharter;

static int failures = 0;

#define CHECK(cond, what)                                                       \
    do {                                                                        \
        if (! (cond)) { std::cerr << "FAIL: " << what << '\n'; ++failures; }    \
    } while (0)

namespace old_way
{

void resample(const dcload::PolyphaseKernel& k, int l, int m, const float* in, long long inFrames,
              float* out, long long outFrames)
{
    const int taps = k.taps();
    for (long long n = 0; n < outFrames; ++n)
    {
        const long long q = n * m, i = q / l, base = i - k.halfTaps();
        const float* c = k.phase((int) (q - i * l));
        if (base >= 0 && base + taps <= inFrames) { out[n] = dcload::dotProduct(c, in + base, taps); continue; }
        float acc = 0.0f;
        for (long long s = std::max<long long>(0, -base); s < std::min<long long>(taps, inFrames - base); ++s)
            acc += c[s] * in[base + s];
        out[n] = acc;
    }
}

void quantise(const float* src, int16_t* dst, int n, float step)
{
    const double inv = 1.0 / (double) step;
    for (int i = 0; i < n; ++i)
    {
        const double q = std::nearbyint((double) src[i] * inv);
        dst[i] = std::isnan(q) ? (int16_t) 0 : (int16_t) std::clamp(q, -32768.0, 32767.0);
    }
}

struct Song { std::vector<std::vector<int16_t>> samples; float step = 0.0f; };

Song decode(juce::AudioFormatReader& reader, double toRate, float gain)
{
    const int channels = (int) reader.numChannels, frames = (int) reader.lengthInSamples;
    juce::AudioBuffer<float> song(channels, frames);
    song.clear();
    CHECK(reader.read(&song, 0, frames, 0, true, true), "whole read failed");
    if (gain != 1.0f) song.applyGain(gain);

    int l = 0, m = 0;
    if (dcload::reduceRatio(reader.sampleRate, toRate, l, m) && dcload::outputFrameCount(frames, l, m) > 0)
    {
        const auto kernel = dcload::acquireKernel(l, m);
        juce::AudioBuffer<float> out(channels, (int) dcload::outputFrameCount(frames, l, m));
        for (int c = 0; c < channels; ++c)
            resample(*kernel, l, m, song.getReadPointer(c), frames, out.getWritePointer(c), out.getNumSamples());
        song = std::move(out);
    }
    else if (toRate > reader.sampleRate)
        dcload::resampleBufferWindowedSinc(song, reader.sampleRate, toRate);

    float lo = 0.0f, hi = 0.0f;
    for (int c = 0; c < channels; ++c)
    {
        const auto r = song.findMinMax(c, 0, song.getNumSamples());
        lo = std::min(lo, r.getStart());
        hi = std::max(hi, r.getEnd());
    }
    Song held;
    held.step = Int16PreloadSource::stepFor(lo, hi);
    for (int c = 0; c < channels; ++c)
    {
        held.samples.emplace_back((size_t) song.getNumSamples());
        quantise(song.getReadPointer(c), held.samples.back().data(), song.getNumSamples(), held.step);
    }
    return held;
}

} // namespace old_way

/// Partials, noise and quiet stretches, different in every channel.
static juce::AudioBuffer<float> music(int channels, int frames, double rate, float peak, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> noise(-1.0f, 1.0f);
    juce::AudioBuffer<float> b(channels, frames);
    for (int c = 0; c < channels; ++c)
        for (int i = 0; i < frames; ++i)
        {
            const double t = i / rate;
            const double quiet = std::fmod(t, 0.7) < 0.1 ? 0.0 : 1.0;
            const double x = 0.5 * std::sin(6.283185307 * (110.0 + 37.0 * c) * t)
                           + 0.3 * std::sin(6.283185307 * 5321.0 * t) + 0.2 * noise(rng);
            b.setSample(c, i, (float) (peak * quiet * x));
        }
    return b;
}

struct Format { const char* name; int bits; std::function<std::unique_ptr<juce::AudioFormat>()> make; };

static const Format formats[] = {
    { "wav16", 16, [] { return std::make_unique<juce::WavAudioFormat>(); } },
    { "wav24", 24, [] { return std::make_unique<juce::WavAudioFormat>(); } },
    { "wav32f", 32, [] { return std::make_unique<juce::WavAudioFormat>(); } },
    { "flac", 24, [] { return std::make_unique<juce::FlacAudioFormat>(); } },
    { "ogg", 16, [] { return std::make_unique<juce::OggVorbisAudioFormat>(); } },
};

static juce::MemoryBlock encode(const Format& f, const juce::AudioBuffer<float>& song, double rate)
{
    juce::MemoryBlock bytes;
    std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::MemoryOutputStream>(bytes, false);
    auto writer = f.make()->createWriterFor(stream, juce::AudioFormatWriterOptions{}
        .withSampleRate(rate).withNumChannels(song.getNumChannels()).withBitsPerSample(f.bits)
        .withQualityOptionIndex(f.bits == 16 && std::strcmp(f.name, "ogg") == 0 ? 6 : 0)
        .withSampleFormat(f.bits == 32 ? juce::AudioFormatWriterOptions::SampleFormat::floatingPoint
                                       : juce::AudioFormatWriterOptions::SampleFormat::automatic));
    CHECK(writer != nullptr, "no writer for " << f.name);
    if (writer != nullptr) writer->writeFromAudioSampleBuffer(song, 0, song.getNumSamples());
    writer.reset();
    return bytes;
}

static std::unique_ptr<juce::AudioFormatReader> open(const Format& f, const juce::MemoryBlock& bytes)
{
    return std::unique_ptr<juce::AudioFormatReader>(
        f.make()->createReaderFor(new juce::MemoryInputStream(bytes, false), true));
}

static bool same(const old_way::Song& a, const Int16PreloadSource& b)
{
    if ((int) a.samples.size() != b.numChannels() || (int) a.samples[0].size() != b.numFrames()) return false;
    if (std::memcmp(&a.step, std::array<float, 1>{ b.step() }.data(), sizeof(float)) != 0) return false;
    for (int c = 0; c < b.numChannels(); ++c)
        if (std::memcmp(a.samples[(size_t) c].data(), b.channelSamples(c), (size_t) b.numFrames() * 2) != 0) return false;
    return true;
}

static void comparePaths(const Format& f, int channels, int frames, double fileRate, double deviceRate,
                         float peak, float gain = 1.0f)
{
    const auto bytes = encode(f, music(channels, frames, fileRate, peak, (uint32_t) (frames + channels)), fileRate);
    auto a = open(f, bytes), b = open(f, bytes);
    CHECK(a != nullptr && b != nullptr, "cannot open " << f.name);
    if (a == nullptr || b == nullptr || a->lengthInSamples <= 0) return;

    const auto expected = old_way::decode(*a, deviceRate, gain);
    dcload::ResampleReport report;
    const auto got = preload::decodeSong(*b, (int) b->numChannels, (int) b->lengthInSamples, deviceRate, gain, report);
    CHECK(got.held != nullptr && same(expected, *got.held),
          f.name << ' ' << channels << "ch " << frames << " frames " << fileRate << " -> " << deviceRate
                 << " peak " << peak << " gain " << gain);
    const bool rateChanges = dcload::loadCanConvert(fileRate, deviceRate)
                          && std::llround(b->lengthInSamples * deviceRate / fileRate) > 0;
    CHECK(got.converted == rateChanges, "converted is " << got.converted << " for " << frames << " frames");
    CHECK(got.converted == report.converted, "the report says something else about the conversion");
}

static void testFormats()
{
    for (const auto& f : formats)
        for (const double fileRate : { 44100.0, 48000.0, 96000.0 })
            for (const double deviceRate : { 0.0, 44100.0, 48000.0, 96000.0 })
                for (const int channels : { 1, 2 })
                    // Two pieces and a bit of input or output, whichever is longer.
                    comparePaths(f, channels, 300001, fileRate, deviceRate == fileRate ? 0.0 : deviceRate,
                                 channels == 1 ? 0.7f : 1.4f);
}

static void testLengths()
{
    const auto& wav = formats[2];
    for (const int frames : { 1, 2, 3, 7, 99, 100, 101, 200, 201, 202, 399, 400, 401, 402, 403, 1000,
                              preload::kPieceFrames - 1, preload::kPieceFrames, preload::kPieceFrames + 1,
                              2 * preload::kPieceFrames, 2 * preload::kPieceFrames + 1, 7 * preload::kPieceFrames + 5 })
        for (const auto rates : { std::pair{ 96000.0, 48000.0 }, { 44100.0, 48000.0 }, { 48000.0, 44100.0 },
                                  { 48000.0, 0.0 }, { 192000.0, 24000.0 }, { 48000.0, 96000.0 } })
            comparePaths(wav, 2, frames, rates.first, rates.second, 1.2f);
    comparePaths(wav, 6, 200000, 96000.0, 48000.0, 0.9f);
    comparePaths(wav, 2, 200000, 96000.0, 48000.0, 0.9f, 1.37f);   // a stored step
    comparePaths(wav, 2, 200000, 48000.0, 0.0, 0.9f, 1.37f);
    comparePaths(wav, 2, 60000, 44101.0, 48000.0, 0.9f);           // no small ratio: windowed sinc
}

/// Any range of the output has the bits of the whole.
static void testRanges()
{
    std::mt19937 rng(7);
    for (const auto rates : { std::pair{ 96000.0, 48000.0 }, { 44100.0, 48000.0 }, { 48000.0, 44100.0 }, { 96000.0, 44100.0 } })
    {
        int l = 0, m = 0;
        CHECK(dcload::reduceRatio(rates.first, rates.second, l, m), "ratio");
        const auto kernel = dcload::acquireKernel(l, m);
        const auto in = music(1, 20000, rates.first, 1.0f, 3);
        const auto frames = dcload::outputFrameCount(20000, l, m);
        std::vector<float> whole((size_t) frames), part((size_t) frames);
        old_way::resample(*kernel, l, m, in.getReadPointer(0), 20000, whole.data(), frames);
        for (int round = 0; round < 300; ++round)
        {
            const auto begin = (long long) (rng() % (unsigned) frames);
            const auto end = std::min(frames, begin + 1 + (long long) (rng() % 90));
            const auto need = dcload::inputRangeFor(l, m, 20000, begin, end);
            // Exactly the frames it may read, so reading past them is caught by the bits.
            std::vector<float> window(in.getReadPointer(0) + need.first, in.getReadPointer(0) + need.last);
            window.push_back(std::numeric_limits<float>::quiet_NaN());
            dcload::resampleChannelRange(*kernel, l, m, window.data(), need.first, 20000, part.data(), begin, end);
            CHECK(std::memcmp(part.data(), whole.data() + begin, (size_t) (end - begin) * sizeof(float)) == 0,
                  "range " << begin << ".." << end << " of " << l << ":" << m);
        }
    }
}

static void testDotProducts()
{
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> value(-1.5f, 1.5f);
    std::vector<float> a(900), b(900);
    for (auto& v : a) v = value(rng);
    for (auto& v : b) v = value(rng);
    for (int n = 0; n < 420; ++n)
    {
        const float* c[4] = { &a[0], &a[31], &a[2], &a[405] };
        const float* x[4] = { &b[5], &b[6], &b[7], &b[411] };
        float plain[4], picked[4];
        dcload::dotProducts4Plain(c, x, n, plain);
        dcload::kDotProducts4(c, x, n, picked);
        for (int k = 0; k < 4; ++k)
        {
            const float one = dcload::dotProduct(c[k], x[k], n);
            CHECK(std::memcmp(&one, &plain[k], 4) == 0 && std::memcmp(&one, &picked[k], 4) == 0, "dot product, " << n << " taps");
        }
    }
}

static void testQuantiser()
{
    std::vector<float> v;
    for (int i = -70000; i <= 70000; ++i) v.push_back((float) i * 0.5f / 32768.0f);   // every tie, and beyond full scale
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    for (const float x : { 0.0f, -0.0f, 1e-40f, 1e30f, -1e30f, inf, -inf, nan, -nan, 3.0f, -3.0f }) v.push_back(x);
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> value(-1.1f, 1.1f);
    for (int i = 0; i < 100003; ++i) v.push_back(value(rng));

    for (const float step : { 1.0f / 32768.0f, 1.06f / 32767.0f, 2.5f / 32768.0f })
    {
        std::vector<int16_t> a(v.size()), b(v.size());
        old_way::quantise(v.data(), a.data(), (int) v.size(), step);
        quantiseToInt16(v.data(), b.data(), (int) v.size(), step);
        CHECK(a == b, "quantiser at step " << step);
    }
}

/// A reader that fails in the middle must fail the open, with helper threads running.
struct FailingReader final : juce::AudioFormatReader
{
    FailingReader() : AudioFormatReader(nullptr, "failing")
    {
        sampleRate = 96000.0; bitsPerSample = 32; usesFloatingPointData = true; numChannels = 2; lengthInSamples = 3000000;
    }
    bool readSamples(int* const*, int, int, juce::int64 start, int n) override { return start + n < 1500000; }
};

static void testFailure()
{
    FailingReader reader;
    for (const double deviceRate : { 0.0, 48000.0 })
    {
        dcload::ResampleReport report;
        CHECK(preload::decodeSong(reader, 2, 3000000, deviceRate, 1.0f, report).held == nullptr, "a failed read was held");
        CHECK(! report.converted, "a failed read was reported as converted");
    }
}

/// Throws in the middle of the song, as the WEM decoder can.
struct ThrowingReader final : juce::AudioFormatReader
{
    ThrowingReader() : AudioFormatReader(nullptr, "throwing")
    {
        sampleRate = 96000.0; bitsPerSample = 32; usesFloatingPointData = true; numChannels = 2; lengthInSamples = 3000000;
    }
    bool readSamples(int* const*, int, int, juce::int64 start, int n) override
    {
        if (start + n >= 1500000) throw std::runtime_error("damaged");
        return true;
    }
};

/// The open fails with the reader's message, and the app goes on.
static void testThrowingReader()
{
    ThrowingReader reader;
    const preload::OpenAgain again = [] { return std::make_unique<ThrowingReader>(); };
    for (const auto& [open, deviceRate] : { std::pair{ preload::OpenAgain{}, 0.0 }, { preload::OpenAgain{}, 48000.0 },
                                            { again, 0.0 }, { again, 48000.0 } })
    {
        std::string message;
        try
        {
            dcload::ResampleReport report;
            (void) preload::decodeSong(reader, 2, 3000000, deviceRate, 1.0f, report, open);
        }
        catch (const std::runtime_error& ex) { message = ex.what(); }
        CHECK(message == "damaged", "the reader's exception was lost, device rate " << deviceRate);
    }
}

/// Damage in a FLAC file: small spots give what they always gave. After a hole
/// that ends a read, the song used to stay silent; now the next piece seeks past
/// the hole and the rest plays at its right time.
static void testDamagedFlac()
{
    const auto& flac = formats[3];
    constexpr int frames = 8 * preload::kPieceFrames;
    const auto whole = encode(flac, music(2, frames, 48000.0, 0.8f, 21), 48000.0);
    const auto good = old_way::decode(*open(flac, whole), 0.0, 1.0f);
    for (int spot = 2; spot < 6; ++spot)
        for (const int size : { 1, 300, 65536, 1000000 })
        {
            auto damaged = whole;
            std::memset(static_cast<char*>(damaged.getData()) + damaged.getSize() * (size_t) spot / 9,
                        spot % 2 ? 0 : 0xff, (size_t) size);
            const auto before = old_way::decode(*open(flac, damaged), 0.0, 1.0f);
            dcload::ResampleReport report;
            const auto now = preload::decodeSong(*open(flac, damaged), 2, frames, 0.0, 1.0f, report).held;
            CHECK(now != nullptr, "a damaged file was not held");
            if (now == nullptr) return;
            const auto parallel = preload::decodeSong(*open(flac, damaged), 2, frames, 0.0, 1.0f, report,
                                                      [&] { return open(flac, damaged); }).held;
            CHECK(parallel != nullptr && std::memcmp(now->channelSamples(0), parallel->channelSamples(0),
                                                     (size_t) frames * sizeof(int16_t)) == 0,
                  size << " damaged bytes at " << spot << "/9 decode differently with several readers");
            if (size < 1000000)
            {
                CHECK(same(before, *now), size << " damaged bytes at " << spot << "/9 decode differently");
                continue;
            }
            constexpr size_t last = 7 * (size_t) preload::kPieceFrames, bytes = preload::kPieceFrames * sizeof(int16_t);
            CHECK(std::memcmp(good.samples[0].data() + last, now->channelSamples(0) + last, bytes) == 0,
                  "the end of the song is wrong after a hole at " << spot << "/9");
        }
}

/// The same for Ogg. What a damaged spot mutes depends on where the reader's
/// blocks start, so several readers must have the blocks of one.
static void testDamagedOgg()
{
    const auto& ogg = formats[4];
    constexpr int frames = 9 * preload::kPieceFrames + 12345;
    const auto whole = encode(ogg, music(2, frames, 48000.0, 0.8f, 22), 48000.0);
    int muted = 0;
    for (int spot = 1; spot < 24; ++spot)
        for (const int size : { 40, 5000, 60000 })
        {
            auto damaged = whole;
            std::memset(static_cast<char*>(damaged.getData()) + damaged.getSize() * (size_t) spot / 25, 0x55,
                        std::min((size_t) size, damaged.getSize() - damaged.getSize() * (size_t) spot / 25));
            const auto one = open(ogg, damaged), again = open(ogg, damaged);
            if (one == nullptr || one->lengthInSamples < 8 * preload::kPieceFrames) continue;
            const auto expected = old_way::decode(*one, 0.0, 1.0f);
            const auto& left = expected.samples[0];
            for (size_t i = 0; i + 700 < left.size(); i += 700)
                if (std::all_of(left.begin() + (long long) i, left.begin() + (long long) i + 700, [](int16_t v) { return v == 0; })) { ++muted; break; }
            dcload::ResampleReport report;
            const auto now = preload::decodeSong(*again, 2, (int) again->lengthInSamples, 0.0, 1.0f, report,
                                                 [&] { return open(ogg, damaged); }).held;
            CHECK(now != nullptr && same(expected, *now), size << " damaged bytes at " << spot << "/25 of an Ogg decode differently");
        }
    CHECK(muted > 20, "the damage muted something in only " << muted << " files");
}

/// What can be wrong with a reader that jumped into the middle of a file.
struct Fault
{
    int         offBy = 0;                   ///< lands this many frames off, and is louder there
    juce::int64 muteFrom = 0, muteTo = 0;    ///< silent for these frames after the jump
    juce::int64 failAfter = -1;              ///< frames until a read fails
    bool        throws = false;
    int         slowMs = 0;                  ///< for each big read after the jump
};

struct FaultyReader final : juce::AudioFormatReader
{
    FaultyReader(const juce::AudioBuffer<float>& song, Fault fault)
        : AudioFormatReader(nullptr, "faulty"), song_(song), fault_(fault)
    {
        sampleRate = 48000.0; bitsPerSample = 32; usesFloatingPointData = true;
        numChannels = (unsigned) song.getNumChannels(); lengthInSamples = song.getNumSamples();
    }
    bool readSamples(int* const* dst, int channels, int at, juce::int64 start, int n) override
    {
        if (start != next_) jumpedTo_ = start;
        next_ = start + n;
        read_ += n;
        if (fault_.failAfter >= 0 && read_ > fault_.failAfter)
        {
            if (fault_.throws) throw std::runtime_error("damaged");
            return false;
        }
        if (jumpedTo_ >= 0 && n > 4096 && fault_.slowMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(fault_.slowMs));
        const int offBy = jumpedTo_ >= 0 ? fault_.offBy : 0;
        for (int c = 0; c < channels; ++c)
            for (int i = 0; i < n; ++i)
            {
                const auto after = start + i - jumpedTo_;
                const bool mute = jumpedTo_ >= 0 && after >= fault_.muteFrom && after < fault_.muteTo;
                reinterpret_cast<float*>(dst[c])[at + i] = mute ? 0.0f
                    : song_.getSample(c, (int) juce::jlimit<juce::int64>(0, lengthInSamples - 1, start + i + offBy))
                          * (offBy != 0 ? 1.7f : 1.0f);
            }
        return true;
    }

private:
    const juce::AudioBuffer<float>& song_;
    const Fault fault_;
    juce::int64 next_ = 0, jumpedTo_ = -1, read_ = 0;
};

enum class Joins { Hold, Differ };

/// Decodes with several readers and compares with one. The samples have to be
/// right whether the joins hold or not.
static void compareSegments(const preload::OpenAgain& again, double deviceRate, Joins joins, const std::string& what)
{
    preload::JumpLimit none;
    auto a = again.open(none), b = again.open(none), c = again.open(none);
    const int channels = (int) a->numChannels, frames = (int) a->lengthInSamples;
    const auto expected = old_way::decode(*a, deviceRate, 1.0f);
    dcload::ResampleReport report;
    const auto got = preload::decodeSong(*b, channels, frames, deviceRate, 1.0f, report, again);
    CHECK(got.held != nullptr && same(expected, *got.held), what);

    if (DecodeThreads::shared().limit() < 2) return;
    preload::PieceSet pieces(channels, frames);
    preload::SegmentedDecode decode(again, *c, channels, frames, 1.0f, nullptr, pieces);
    CHECK(decode.run() && decode.threads() > 1, what << ": not decoded in segments");
    CHECK((decode.redone() == 0) == (joins == Joins::Hold), what << ": " << decode.redone() << " segments decoded again");
}

static void testSegments()
{
    const int frames = 9 * preload::kPieceFrames + 12345;
    for (const auto& f : formats)
        for (const double fileRate : { 44100.0, 48000.0, 96000.0 })
            for (const int channels : { 1, 2 })
            {
                const auto bytes = encode(f, music(channels, frames, fileRate, 1.1f, 77), fileRate);
                const preload::OpenAgain again([&] { return open(f, bytes); }, f.name[0] == 'w');
                for (const double deviceRate : { 0.0, 48000.0, 96000.0 })
                    compareSegments(again, deviceRate == fileRate ? 0.0 : deviceRate, Joins::Hold,
                                    std::string(f.name) + " in segments, " + std::to_string((int) fileRate) + " -> "
                                        + std::to_string((int) deviceRate) + ", " + std::to_string(channels) + "ch");
            }

    const auto faulty = [&](const juce::AudioBuffer<float>& b, Fault fault) -> preload::OpenAgain
    {
        return [&b, fault] { return std::make_unique<FaultyReader>(b, fault); };
    };
    const auto loud = music(2, frames, 48000.0, 0.8f, 79);
    const auto muteBetween = [&](int first, int last)
    {
        auto song = loud;
        song.clear(first, last - first);
        return song;
    };

    // Silent parts keep the work of every reader, wherever the sound is back.
    constexpr int piece = preload::kPieceFrames;
    for (const auto& [name, from, to] : { std::tuple{ "over a join", 3 * piece, 5 * piece + 777 }, { "from the start", 0, 5 * piece },
                                          { "to the end", 4 * piece, frames }, { "in the whole song", 0, frames },
                                          { "up to the last 1000 frames of a segment", 4 * piece, 9 * piece + 12345 - 1000 } })
    {
        const auto song = muteBetween(from, to);
        for (const auto& f : { formats[0], formats[3], formats[4] })
        {
            const auto bytes = encode(f, song, 48000.0);
            const preload::OpenAgain again([&] { return open(f, bytes); }, f.name[0] == 'w');
            for (const double deviceRate : { 0.0, 96000.0 })
                compareSegments(again, deviceRate, Joins::Hold, std::string(f.name) + ", silence " + name);
        }
    }

    for (const double deviceRate : { 0.0, 96000.0 })
    {
        compareSegments(faulty(loud, {}), deviceRate, Joins::Hold, "a good seek");
        for (const int offBy : { 1, -1, 1024 })
            compareSegments(faulty(loud, { offBy }), deviceRate, Joins::Differ, "a seek that is off by " + std::to_string(offBy));
        // Silent after the jump, then right: whatever is noted for the proof was right.
        for (const int mute : { 4096, 4500, 12000, piece, 3 * piece })
            compareSegments(faulty(loud, { 0, 0, mute }), deviceRate, Joins::Differ,
                            "a reader that is silent for " + std::to_string(mute) + " frames after a seek");
    }
    // The first sound of the second segment, which starts at piece 5 of 10, is at
    // the very end of that piece, and its reader leaves it out.
    const auto late = muteBetween(5 * piece, 6 * piece - 300);
    constexpr int before = 5 * piece % 4096;   // frames the reader reads before the segment
    compareSegments(faulty(late, { 0, before + piece - 300, before + piece }), 0.0, Joins::Differ, "a sound at the end of a piece");
    compareSegments(faulty(late, {}), 0.0, Joins::Hold, "a sound at the end of a piece, heard");

    // The wrong reader is still busy with a piece when the one before it has
    // decoded that piece again. What it writes last must not win.
    compareSegments(faulty(loud, { 1, 0, 0, -1, false, 60 }), 0.0, Joins::Differ, "a wrong reader that is slow to stop");

    const auto brief = music(2, 7 * piece, 48000.0, 0.8f, 80);
    int opened = 0;
    dcload::ResampleReport report;
    FaultyReader reader(brief, {});
    preload::decodeSong(reader, 2, brief.getNumSamples(), 0.0, 1.0f, report, [&] { ++opened; return std::make_unique<FaultyReader>(brief, Fault{}); });
    CHECK(opened == 0, "a short song was opened again");
}

namespace dotcharter
{
struct PackedSamplesTestAccess
{
    /// The fast way to read the bits against the plain one, for every width.
    static void compareUnpackers()
    {
        std::mt19937 rng(17);
        std::vector<uint8_t> bytes(4096);
        for (auto& b : bytes) b = (uint8_t) rng();
        for (int w = 1; w <= PackedSamples::kMaxWidth; ++w)
            for (int count = 1; count <= PackedSamples::kBlockFrames; ++count)
            {
                int32_t a[PackedSamples::kBlockFrames], b[PackedSamples::kBlockFrames];
                PackedSamples::unpackBitsPlain(bytes.data() + count, w, count, a);
                PackedSamples::kUnpackBits(bytes.data() + count, w, count, b);
                CHECK(std::memcmp(a, b, (size_t) count * 4) == 0, count << " numbers of " << w << " bits");
            }
    }

    /// Changes one sample in the last channel of block `b`.
    static void damage(PackedSamples& packed, int b)
    {
        uint8_t* part = packed.parts_[(size_t) (b / PackedSamples::kPartBlocks)].get();
        uint32_t offset;
        std::memcpy(&offset, part + (size_t) (b % PackedSamples::kPartBlocks) * sizeof offset, sizeof offset);
        const uint8_t* p = part + offset;
        int32_t x[PackedSamples::kBlockFrames];
        for (int c = 0; c + 1 < packed.channels_; ++c)
            p = PackedSamples::unpackChannel(p + sizeof(PackedSamples::Head), PackedSamples::readHead(p), packed.framesIn(b), x);
        part[(p - part) + (std::ptrdiff_t) sizeof(PackedSamples::Head)] ^= 1;
    }
};
} // namespace dotcharter

/// Packs songs at once and waits for it.
struct PackNow
{
    std::atomic<int64_t> givenBack{ 0 };
    DecodeThreads        decoding{ 1 };
    PreloadPacker        packer{ [this](int64_t bytes) { givenBack += bytes; }, std::chrono::milliseconds(0), decoding };

    void operator()(Int16PreloadSource& song)
    {
        packer.add(song.samples());
        CHECK(packer.waitUntilDone(std::chrono::seconds(60)), "packing takes more than a minute");
    }
};

static void testPacking()
{
    PackedSamplesTestAccess::compareUnpackers();

    PackNow packNow;
    std::mt19937 rng(18);
    struct Content { const char* name; std::function<int(int, int)> at; bool smaller; };
    const Content contents[] = {
        { "silence", [](int, int) { return 0; }, true },
        { "one constant", [](int, int) { return -7; }, true },
        { "full noise", [&](int, int) { return (int) (int16_t) rng(); }, false },
        { "full square", [](int c, int i) { return (i + c) % 2 ? 32767 : -32768; }, false },
        { "opposite channels", [](int c, int i) { return (i / 50 + c) % 2 ? 32767 : -32768; }, false },
        { "ramp", [](int c, int i) { return (int) (int16_t) (i * 37 + c); }, false },
        { "tone", [](int c, int i) { return (int) (12000.0 * std::sin(i * 0.03 + 0.001 * c)); }, true },
        { "quiet, then loud", [&](int, int i) { return i % 1024 < 900 ? (int) (rng() % 5) : (int) (int16_t) rng(); }, true },
    };
    std::vector<int> lengths;
    for (int n = 1; n <= 513; ++n) lengths.push_back(n);
    lengths.push_back(100000);
    lengths.push_back(140000);   // two parts

    for (const auto& content : contents)
        for (const int frames : lengths)
            for (const int channels : { 1, 2, 3 })
            {
                juce::AudioBuffer<float> song(channels, frames);
                for (int c = 0; c < channels; ++c)
                    for (int i = 0; i < frames; ++i) song.setSample(c, i, (float) content.at(c, i) / 32768.0f);
                Int16PreloadSource plain(song), packed(song);
                packNow(packed);
                if (frames >= 100000)
                {
                    if (content.smaller || std::strcmp(content.name, "full noise") == 0)
                        CHECK(packed.samples()->isPacked() == content.smaller, content.name << " packed: " << packed.samples()->isPacked());
                    CHECK(! packed.samples()->isPacked() || packed.samples()->bytesHeld() < plain.samples()->bytesHeld() / 8 * 7 + 1,
                          content.name << " grew");
                }
                std::vector<int16_t> got((size_t) frames);
                for (int c = 0; c < channels; ++c)
                {
                    packed.samples()->copy(c, 0, frames, got.data());
                    CHECK(std::memcmp(got.data(), plain.channelSamples(c), (size_t) frames * 2) == 0,
                          content.name << ", " << frames << " frames, channel " << c << " of " << channels);
                }
            }

    // Playing: any block size from any frame, and past the end.
    const auto song = music(2, 5000, 48000.0, 0.02f, 19);
    Int16PreloadSource plain(song), packed(song);
    packNow(packed);
    CHECK(packed.samples()->isPacked(), "a quiet song was not packed");
    juce::AudioBuffer<float> a(3, 700), b(3, 700);
    const auto play = [&](int n)
    {
        for (auto* x : { &a, &b })
            for (int c = 0; c < 3; ++c) juce::FloatVectorOperations::fill(x->getWritePointer(c), 9.0f, 700);
        plain.getNextAudioBlock({ &a, 3, n });
        packed.getNextAudioBlock({ &b, 3, n });
        bool ok = plain.getNextReadPosition() == packed.getNextReadPosition();
        for (int c = 0; c < 3; ++c) ok = ok && std::memcmp(a.getReadPointer(c), b.getReadPointer(c), 700 * sizeof(float)) == 0;
        return ok;
    };
    for (int start = 0; start < 5100; start += start < 600 || start > 4900 ? 1 : 37)
    {
        plain.setNextReadPosition(start);
        packed.setNextReadPosition(start);
        for (int k = 0; k < 4; ++k)
        {
            const int n = 1 + (int) (rng() % 690);
            CHECK(play(n), "playing " << n << " frames after a seek to " << start);
        }
    }
}

/// Packed samples that differ anywhere are never played: the song stays plain.
static void testDamagedPacking()
{
    constexpr int frames = 300000, last = (frames - 1) / PackedSamples::kBlockFrames;   // three parts
    auto song = music(2, frames, 48000.0, 0.02f, 101);
    // Never silent and never the same left and right, so that every block has a sample to damage.
    for (int c = 0; c < 2; ++c) juce::FloatVectorOperations::add(song.getWritePointer(c), 0.05f * (float) (c + 1), frames);
    for (const int block : { 0, 511, 512, last })
    {
        PackNow packNow;
        bool damaged = false;
        packNow.packer.setBeforeCheck([&](PackedSamples& packed)
        {
            PackedSamplesTestAccess::damage(packed, block);
            damaged = true;
        });
        Int16PreloadSource held(song);
        const auto before = held.samples()->bytesHeld();
        held.samples()->charge(before);
        packNow(held);
        CHECK(damaged, "the song was never packed, so nothing was compared");
        CHECK(! held.samples()->isPacked(), "a song with a wrong block " << block << " was packed");
        CHECK(held.samples()->bytesHeld() == before && held.samples()->charged() == before && packNow.givenBack == 0,
              "a song that stayed plain is charged as packed");

        // The next one is not held up by it.
        packNow.packer.setBeforeCheck({});
        Int16PreloadSource good(song);
        packNow(good);
        CHECK(good.samples()->isPacked(), "a good song after a wrong one was not packed");
    }
}

/// Six stems play together, with jumps, while they are packed. Every sample of
/// every block has to be right, before, during and after the change.
static void testPackingWhilePlaying()
{
    constexpr int stems = 6, frames = 700000;   // over 2 MB each, so freed memory is really gone
    std::vector<juce::AudioBuffer<float>> songs;
    for (int s = 0; s < stems; ++s) songs.push_back(music(2, frames, 48000.0, 0.02f + 0.01f * (float) s, 90u + (unsigned) s));

    for (int round = 0; round < 6; ++round)
    {
        PackNow packNow;
        std::vector<std::unique_ptr<Int16PreloadSource>> played;
        std::vector<std::unique_ptr<Int16PreloadSource>> plain;
        int64_t before = 0;
        for (const auto& song : songs)
        {
            plain.push_back(std::make_unique<Int16PreloadSource>(song));
            played.push_back(std::make_unique<Int16PreloadSource>(song));
            const auto bytes = played.back()->samples()->bytesHeld();
            played.back()->samples()->charge(bytes);
            before += bytes;
        }

        std::atomic<bool> stop{ false };
        std::atomic<int>  wrong{ 0 }, blocks{ 0 }, mixed{ 0 };
        std::thread audio([&]
        {
            std::mt19937 rng(500u + (unsigned) round);
            juce::AudioBuffer<float> a(2, 600), b(2, 600);
            int at = 0;
            while (! stop)
            {
                const int n = round % 2 == 0 ? 64 : 1 + (int) (rng() % 600);
                if (rng() % 3 == 0) at = (int) (rng() % (unsigned) frames);   // a jump
                int packed = 0;
                for (int s = 0; s < stems; ++s)
                {
                    packed += played[(size_t) s]->samples()->isPacked() ? 1 : 0;
                    plain[(size_t) s]->setNextReadPosition(at);
                    if (played[(size_t) s]->getNextReadPosition() != at) played[(size_t) s]->setNextReadPosition(at);
                    plain[(size_t) s]->getNextAudioBlock({ &a, 0, n });
                    played[(size_t) s]->getNextAudioBlock({ &b, 0, n });
                    for (int c = 0; c < 2; ++c)
                        if (std::memcmp(a.getReadPointer(c), b.getReadPointer(c), (size_t) n * sizeof(float)) != 0) ++wrong;
                }
                if (packed > 0 && packed < stems) ++mixed;
                at = (int) played[0]->getNextReadPosition();
                if (at >= frames) at = 0;
                ++blocks;
            }
        });
        while (blocks < 200) std::this_thread::yield();
        for (auto& song : played) packNow.packer.add(song->samples());

        // Never more than one song in both forms.
        bool done = false;
        while (! done)
        {
            done = packNow.packer.waitUntilDone(std::chrono::milliseconds(1));
            int both = 0;
            for (auto& song : played)
                both += song->samples()->bytesHeld() > (int64_t) frames * 4 ? 1 : 0;
            CHECK(both <= 1, both << " songs were held twice at the same time");
        }
        const int then = blocks;
        while (blocks < then + 3000) std::this_thread::yield();
        stop = true;
        audio.join();
        CHECK(wrong == 0, wrong << " wrong channels in " << blocks << " blocks");
        CHECK(mixed > 0, "no block played plain and packed songs together, so the change was not tested");

        int64_t charged = 0;
        for (auto& song : played)
        {
            CHECK(song->samples()->isPacked(), "a song was not packed");
            CHECK(song->samples()->charged() == song->samples()->bytesHeld(), "the charge is not what is held");
            charged += song->samples()->takeCharge();
        }
        CHECK(charged + packNow.givenBack == before, "the budget lost or won bytes");
    }
}

/// Songs close at any moment of the packing, and so does the engine.
static void testClosingWhilePacking()
{
    const auto song = music(2, 400000, 48000.0, 0.02f, 97);
    std::mt19937 rng(98);
    int plain = 0, packed = 0;
    for (int round = 0; round < 150; ++round)
    {
        std::vector<std::weak_ptr<PreloadedSamples>> left;
        std::atomic<int64_t> budget{ 0 };
        DecodeThreads decoding(1);
        {
            PreloadPacker packer([&](int64_t bytes) { budget -= bytes; }, std::chrono::milliseconds(0), decoding);
            std::vector<std::unique_ptr<Int16PreloadSource>> songs;
            for (int s = 0; s < 3; ++s)
            {
                songs.push_back(std::make_unique<Int16PreloadSource>(song));
                const auto& samples = songs.back()->samples();
                samples->charge(samples->bytesHeld());
                budget += samples->bytesHeld();
                left.push_back(samples);
                packer.add(samples);
            }
            juce::AudioBuffer<float> out(2, 64);
            for (auto& s : songs)
            {
                const auto until = PreloadPacker::Clock::now() + std::chrono::microseconds(rng() % 1500);
                // One in every second round plays until it is packed, or a slow packer would leave only plain ones.
                const bool wait = &s == &songs[(size_t) (round % 3)] && round % 2 == 0;
                while (PreloadPacker::Clock::now() < until || (wait && ! s->samples()->isPacked())) s->getNextAudioBlock({ &out, 0, 64 });
                (s->samples()->isPacked() ? packed : plain) += 1;
                budget -= s->samples()->takeCharge();
                s.reset();
            }
            if (round % 2 == 0) CHECK(packer.waitUntilDone(std::chrono::seconds(20)), "a closed song keeps the packer busy");
        }
        for (const auto& samples : left) CHECK(samples.expired(), "a closed song is still in memory");
        CHECK(budget == 0, "closing left " << budget << " bytes in the budget");
    }
    CHECK(plain > 20 && packed > 20, "closed " << plain << " plain and " << packed << " packed songs: too one-sided");
}

/// Opening a song goes first: nothing is packed next to it.
static void testPackingWaitsForLoading()
{
    const auto song = music(2, 300000, 48000.0, 0.02f, 99);
    Int16PreloadSource held(song);
    PackNow packNow;
    {
        const DecodeThreads::Song opening(packNow.decoding);
        auto closed = std::make_unique<Int16PreloadSource>(song);
        const std::weak_ptr<PreloadedSamples> left = closed->samples();
        packNow.packer.add(closed->samples());
        packNow.packer.add(held.samples());
        CHECK(! packNow.packer.waitUntilDone(std::chrono::milliseconds(150)) && ! held.samples()->isPacked(),
              "a song was packed while another one opened");
        // The next song needs this memory.
        closed.reset();
        CHECK(left.expired(), "a closed song stays in memory until the loading is over");
    }
    CHECK(packNow.packer.waitUntilDone(std::chrono::seconds(20)) && held.samples()->isPacked(), "the song was not packed afterwards");

    // Closed in the middle of the packing, while another song opens.
    {
        const auto large = music(2, 3000000, 48000.0, 0.02f, 100);
        auto closed = std::make_unique<Int16PreloadSource>(large);
        const std::weak_ptr<PreloadedSamples> left = closed->samples();
        packNow.packer.add(closed->samples());
        while (left.use_count() < 2) std::this_thread::yield();
        const DecodeThreads::Song opening(packNow.decoding);
        closed.reset();
        CHECK(packNow.packer.waitUntilDone(std::chrono::seconds(5)) && left.expired(), "a closed song waits for the loading");
    }

    // A block that never ends keeps the plain samples alive, and nothing hangs.
    Int16PreloadSource other(song);
    {
        const PreloadedSamples::Read block(*other.samples());
        CHECK(block.packed() == nullptr, "a new song starts packed");
        packNow.packer.add(other.samples());
        while (! other.samples()->isPacked()) std::this_thread::yield();
        CHECK(! packNow.packer.waitUntilDone(std::chrono::milliseconds(50)), "the plain samples went away under a block that reads them");
        CHECK(other.samples()->bytesHeld() > (int64_t) other.numFrames() * 4, "the plain samples are gone");
    }
    CHECK(packNow.packer.waitUntilDone(std::chrono::seconds(20)), "the plain samples stayed after the block");
    CHECK(other.samples()->bytesHeld() < (int64_t) other.numFrames() * 4, "the plain samples stayed after the block");
}

/// Every reader has a fault of its own, on songs with silence anywhere: whoever
/// takes over from whom, the samples are those of one reader.
static void testFaultyReaders()
{
    constexpr int piece = preload::kPieceFrames, frames = 17 * piece + 999;
    const auto loud = music(1, frames, 48000.0, 0.8f, 81);
    std::mt19937 rng(2198);
    const auto upTo = [&](int n) { return (int) (rng() % (unsigned) n); };
    for (int round = 0; round < 80; ++round)
    {
        auto song = loud;
        for (int k = upTo(4); k > 0; --k)
        {
            const int from = upTo(frames), n = std::min(frames - from, upTo(7 * piece));
            song.clear(from, n);
        }
        std::vector<Fault> faults(8);
        for (auto& f : faults)
            switch (upTo(5))
            {
                case 0: f.offBy = upTo(2) ? 1 : -700; break;
                case 1: f.muteTo = upTo(5 * piece); break;
                case 2: f.failAfter = upTo(frames); f.throws = upTo(2) != 0; break;
                default: break;
            }
        std::atomic<unsigned> next{ 0 };
        const preload::OpenAgain again = [&] { return std::make_unique<FaultyReader>(song, faults[next++ % faults.size()]); };
        const double deviceRate = round % 3 == 0 ? 44100.0 : 0.0;
        FaultyReader good(song, {}), alone(song, {});
        const auto expected = old_way::decode(alone, deviceRate, 1.0f);
        dcload::ResampleReport report;
        const auto got = preload::decodeSong(good, 1, frames, deviceRate, 1.0f, report, again);
        CHECK(got.held != nullptr && same(expected, *got.held), "faulty readers, round " << round);
    }
}

/// Which songs get more readers.
static void testMoreReaders()
{
    juce::AudioFormatManager formatManager;
    formatManager.registerBasicFormats();
    const auto again = [&](const Format& f, const juce::MemoryBlock& bytes)
    {
        return preload::moreReaders(*open(f, bytes), formatManager, [&] { return std::make_unique<juce::MemoryInputStream>(bytes, false); });
    };
    const auto song = music(2, 50000, 48000.0, 0.8f, 5);
    for (const auto& f : formats)
    {
        const auto bytes = encode(f, song, 48000.0);
        const auto more = again(f, bytes);
        preload::JumpLimit none;
        CHECK(more.open != nullptr && more.open(none) != nullptr && more.open(none)->lengthInSamples == 50000, f.name << " is not opened again");
        CHECK(more.exactSeeks == (f.name[0] == 'w'), f.name << ": wrong idea of its seeks");
    }

    // A sound just after the start of a segment, and silence before it: libFLAC needs
    // a thousand guesses to get there, so the first jump gives up.
    constexpr int piece = preload::kPieceFrames, frames = 40 * piece;
    auto late = music(1, frames, 48000.0, 0.8f, 6);
    late.clear(0, 20 * piece + 4096);
    const auto bytesOfLate = encode(formats[3], late, 48000.0);
    for (const bool limited : { false, true })
    {
        preload::JumpLimit limit;
        if (limited) limit.seeksLeft = preload::JumpLimit::kSeeks;
        const std::unique_ptr<juce::AudioFormatReader> reader(again(formats[3], bytesOfLate).open(limit));
        juce::AudioBuffer<float> some(1, 4096);
        (void) reader->read(&some, 0, 4096, 20 * piece, true, true);
        CHECK(limit.gaveUp == limited, "a jump of a FLAC reader " << (limited ? "did not give up" : "gave up without a limit"));
    }
    // From some seconds earlier it gets there.
    compareSegments(again(formats[3], bytesOfLate), 0.0, Joins::Hold, "a FLAC reader that gives up");

    // JUCE decodes such a file from start to end each time it is opened.
    auto bytes = encode(formats[3], song, 48000.0);
    auto* data = static_cast<unsigned char*>(bytes.getData());
    data[21] &= 0xf0;
    std::fill_n(data + 22, 4, (unsigned char) 0);
    CHECK(open(formats[3], bytes)->lengthInSamples == 50000, "a FLAC without a length did not open");
    CHECK(again(formats[3], bytes).open == nullptr, "a FLAC without a length is opened more than once");
}

/// All songs together never use more threads than there are places, and each one
/// gets done, with or without helpers.
static void testDecodeThreads()
{
    using namespace std::chrono_literals;
    DecodeThreads threads(2);
    std::atomic<int> running{ 0 }, most{ 0 }, done{ 0 };
    const auto work = [&]
    {
        const int n = ++running;
        for (int m = most; n > m && ! most.compare_exchange_weak(m, n);) {}
        std::this_thread::sleep_for(2ms);
        --running;
    };
    std::vector<std::thread> songs;
    for (int i = 0; i < 6; ++i)
        songs.emplace_back([&]
        {
            const DecodeThreads::Song place(threads);
            DecodeThreads::Helpers helpers(threads);
            std::vector<std::thread> pool;
            for (int h = 0; h < 3; ++h) pool.emplace_back([&] { helpers.run(work); });
            for (int k = 0; k < 5; ++k) work();
            helpers.finish();
            for (auto& t : pool) t.join();
            ++done;
        });
    for (auto& t : songs) t.join();
    CHECK(done == 6 && most <= 2 && threads.peak() == 2, most << " threads decoded at once with 2 places");
    CHECK(threads.take(5) == 2 && threads.take(1) == 0, "take gave places that are not there");
    threads.leave(2);

    // The real thing: six songs at once, with a conversion.
    const auto song = music(2, 9 * preload::kPieceFrames, 48000.0, 0.8f, 82);
    FaultyReader one(song, {});
    const auto expected = old_way::decode(one, 96000.0, 1.0f);
    std::atomic<int> right{ 0 };
    songs.clear();
    for (int i = 0; i < 6; ++i)
        songs.emplace_back([&, i]
        {
            FaultyReader reader(song, {});
            dcload::ResampleReport report;
            const preload::OpenAgain again = [&] { return std::make_unique<FaultyReader>(song, Fault{}); };
            const auto got = preload::decodeSong(reader, 2, song.getNumSamples(), 96000.0, 1.0f, report, i % 2 ? again : preload::OpenAgain{});
            if (got.held != nullptr && same(expected, *got.held)) ++right;
        });
    for (auto& t : songs) t.join();
    CHECK(right == 6, "only " << right << " of six songs were right");
    CHECK(DecodeThreads::shared().peak() <= DecodeThreads::shared().limit(),
          DecodeThreads::shared().peak() << " threads decoded at once, " << DecodeThreads::shared().limit() << " are allowed");
    std::cout << "at most " << DecodeThreads::shared().peak() << " of " << DecodeThreads::shared().limit() << " decode threads\n";
}

/// One song and one helper wait, and two places come back together: both get on,
/// whichever of them wakes up first.
static void testFreePlaceIsUsed()
{
    using namespace std::chrono_literals;
    int stuck = 0;
    for (int round = 0; round < 200 && stuck == 0; ++round)
    {
        DecodeThreads threads(2);
        threads.take(2);
        DecodeThreads::Helpers helpers(threads);
        std::atomic<bool> helped{ false }, songOpen{ false }, end{ false };
        std::thread helper([&] { helpers.run([&] { helped = true; }); });
        std::this_thread::sleep_for(1ms);
        std::thread song([&]
        {
            const DecodeThreads::Song place(threads);
            songOpen = true;
            while (! end) std::this_thread::sleep_for(100us);
        });
        std::this_thread::sleep_for(1ms);
        threads.leave(2);
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (! (helped && songOpen) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(100us);
        if (! helped || ! songOpen) ++stuck;
        end = true;
        helpers.finish();
        helper.join();
        song.join();
    }
    CHECK(stuck == 0, "a free place stayed empty while a helper waited for it");
}

/// A WEM decoder that is open but no longer read keeps no places, so songs can load.
static void testIdleWemKeepsNoPlaces()
{
    using namespace std::chrono_literals;
    const int frames = dcwem::kWemEncodeSampleRate * 20;
    std::vector<float> pcm((size_t) frames * (size_t) dcwem::kWemEncodeChannels);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = 0.25f * (float) std::sin(0.03 * (double) i);
    auto wem = std::make_shared<std::vector<uint8_t>>();
    dcwem::WemEncodeStats stats;
    std::string error;
    CHECK(dcwem::encodeVorbisWem(pcm.data(), frames, dcwem::kWemEncodeChannels, dcwem::kWemEncodeSampleRate, *wem, stats, error),
          "no .wem to test with: " << error);
    const auto decoder = dcwem::WemVorbisDecoder::open(wem, dcwem::Variant::Auto, error);
    CHECK(decoder != nullptr, "the .wem did not open: " << error);
    if (decoder == nullptr) return;
    decoder->enableParallelDecode(4, 64);

    std::vector<float> left(1024), right(1024);
    float* dest[] = { left.data(), right.data() };
    CHECK(decoder->read(dest, 2, 1024) == 1024 && decoder->parallelBatches() >= 2, "no batch was decoded ahead");

    auto& threads = DecodeThreads::shared();
    int free = 0;
    const auto until = std::chrono::steady_clock::now() + 10s;
    while (free < threads.limit() && std::chrono::steady_clock::now() < until)
    {
        free += threads.take(threads.limit());
        std::this_thread::sleep_for(1ms);
    }
    CHECK(free == threads.limit(), "an idle .wem decoder keeps " << threads.limit() - free << " of " << threads.limit() << " places");
    threads.leave(free);
}

int main()
{
    testDotProducts();
    testQuantiser();
    testRanges();
    testLengths();
    testFormats();
    testFailure();
    testThrowingReader();
    testDamagedFlac();
    testDamagedOgg();
    testMoreReaders();
    testSegments();
    testPacking();
    testDamagedPacking();
    testPackingWhilePlaying();
    testClosingWhilePacking();
    testPackingWaitsForLoading();
    testFaultyReaders();
    testDecodeThreads();
    testFreePlaceIsUsed();
    testIdleWemKeepsNoPlaces();
    if (failures == 0) std::cout << "preload_decode: all passed\n";
    return failures == 0 ? 0 : 1;
}
