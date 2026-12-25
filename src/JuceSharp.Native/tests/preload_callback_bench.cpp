// What six loaded stems cost the audio callback, plain and packed. Not a test:
// it prints times. Run it by hand on a quiet PC.
//
//   juce_sharp_preload_callback_bench [16-bit wav files]
//
// Without files it makes music-like stems. The cache is dirtied between blocks,
// because in the player other work runs there too.

#include "Int16PreloadSource.h"
#include "PreloadPacker.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <cstdio>
#include <random>

using namespace dotcharter;

namespace
{

constexpr int kStems = 6;

juce::AudioBuffer<float> stem(int index, int frames, double rate)
{
    std::mt19937 rng(2214u + (unsigned) index);
    std::normal_distribution<float> noise(0.0f, 1.0f);
    juce::AudioBuffer<float> out(2, frames);
    const double f = 80.0 * (index + 1);
    float low = 0.0f;
    for (int i = 0; i < frames; ++i)
    {
        const double t = i / rate, beat = std::fmod(t, 0.5);
        const float tone = (float) (std::exp(-6.0 * beat) * std::sin(6.283185307 * f * t));
        low += 0.2f * (noise(rng) - low);
        out.setSample(0, i, 0.35f * tone + 0.01f * low);
        out.setSample(1, i, 0.30f * tone + 0.012f * low);
    }
    return out;
}

struct Times { double mean, p99, p999, worst; };

Times measure(std::vector<std::unique_ptr<Int16PreloadSource>>& stems, int block, bool seeking, int blocks)
{
    std::vector<uint8_t> other(8 << 20);
    juce::AudioBuffer<float> one(2, block), mix(2, block);
    std::mt19937 rng(7);
    std::vector<double> us;
    us.reserve((size_t) blocks);
    const double tick = 1e6 / (double) juce::Time::getHighResolutionTicksPerSecond();
    unsigned sum = 0;
    int at = 0;
    for (int b = 0; b < blocks; ++b)
    {
        for (size_t i = 0; i < other.size(); i += 64) sum += other[i]++;
        if (seeking || at + block >= stems[0]->numFrames()) at = (int) (rng() % (unsigned) (stems[0]->numFrames() - block));
        const auto t0 = juce::Time::getHighResolutionTicks();
        mix.clear();
        for (auto& s : stems)
        {
            s->setNextReadPosition(at);
            s->getNextAudioBlock({ &one, 0, block });
            for (int c = 0; c < 2; ++c) mix.addFrom(c, 0, one, c, 0, block);
        }
        us.push_back((double) (juce::Time::getHighResolutionTicks() - t0) * tick);
        at += block;
    }
    if (sum == 1) std::puts("");
    double total = 0.0;
    for (const double u : us) total += u;
    std::sort(us.begin(), us.end());
    return { total / blocks, us[(size_t) (blocks * 0.99)], us[(size_t) (blocks * 0.999)], us.back() };
}

} // namespace

int main(int argc, char** argv)
{
    juce::Process::setPriority(juce::Process::HighPriority);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::printf("us per callback, %d stems\nrate   block  seeking  held    mean    p99   p99.9   worst   (block lasts)\n", kStems);
    PreloadPacker packer([](int64_t) {}, std::chrono::milliseconds(0));
    for (const double rate : { 48000.0, 96000.0 })
    {
        std::vector<std::unique_ptr<Int16PreloadSource>> plain, packed;
        int64_t bytes[2] = {};
        for (int s = 0; s < kStems; ++s)
        {
            juce::AudioBuffer<float> song;
            if (argc > 1)
            {
                juce::WavAudioFormat wav;
                std::unique_ptr<juce::AudioFormatReader> r(wav.createReaderFor(
                    juce::File::getCurrentWorkingDirectory().getChildFile(argv[1 + s % (argc - 1)]).createInputStream().release(), true));
                if (r == nullptr) { std::puts("can't read a file"); return 1; }
                song.setSize(2, (int) std::min<juce::int64>(r->lengthInSamples, (juce::int64) (rate * 120)));
                r->read(&song, 0, song.getNumSamples(), 0, true, true);
            }
            else song = stem(s, (int) (rate * 60), rate);
            plain.push_back(std::make_unique<Int16PreloadSource>(song));
            packed.push_back(std::make_unique<Int16PreloadSource>(song));
            packer.add(packed.back()->samples());
            packer.waitUntilDone(std::chrono::minutes(1));
            bytes[0] += plain.back()->samples()->bytesHeld();
            bytes[1] += packed.back()->samples()->bytesHeld();
        }
        // Songs that are packed and freed next to the measured ones, all the time.
        std::atomic<bool> stop{ true };
        const auto keepPacking = [&]
        {
            while (! stop)
            {
                auto more = std::make_shared<PreloadedSamples>(2, plain[0]->numFrames());
                for (int c = 0; c < 2; ++c) plain[0]->samples()->copy(c, 0, plain[0]->numFrames(), more->plain(c));
                packer.add(more);
                packer.waitUntilDone(std::chrono::minutes(1));
            }
        };
        std::printf("packed to %.0f %%\n", 100.0 * (double) bytes[1] / (double) bytes[0]);
        for (const bool p : { false, true })
        {
            stop = false;
            std::thread other(keepPacking);
            const auto t = measure(p ? packed : plain, 64, false, 10000);
            stop = true;
            other.join();
            std::printf("%6.0f %5d  %-7s  %-6s %6.2f %6.2f %7.2f %7.2f   while others are packed\n", rate, 64, "no",
                        p ? "packed" : "plain", t.mean, t.p99, t.p999, t.worst);
        }
        for (const int block : { 64, 256 })
            for (const bool seeking : { false, true })
                for (int round = 0; round < 2; ++round)
                    for (const bool p : { false, true })
                    {
                        const auto t = measure(p ? packed : plain, block, seeking, 10000);
                        std::printf("%6.0f %5d  %-7s  %-6s %6.2f %6.2f %7.2f %7.2f   (%.0f)\n", rate, block,
                                    seeking ? "yes" : "no", p ? "packed" : "plain", t.mean, t.p99, t.p999, t.worst, block * 1e6 / rate);
                    }
    }
    return 0;
}
