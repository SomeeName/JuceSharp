// What a slowed song costs the audio callback: alone, and with 4 or 6 stems. Not a
// test: it prints times. Run it by hand on a quiet PC. The whole engine runs on the
// null device, so no sound device is opened.

#include "AudioEngine.h"
#include "NullAudioIODevice.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <cstdio>
#include <random>

using namespace dotcharter;

namespace
{

constexpr int kSeconds = 14;

juce::MemoryBlock music(int index, int rate)
{
    std::mt19937 rng(2487u + (unsigned) index);
    std::normal_distribution<float> noise(0.0f, 1.0f);
    juce::AudioBuffer<float> song(2, kSeconds * rate);
    const double f = 80.0 * (index + 1);
    for (int i = 0; i < song.getNumSamples(); ++i)
    {
        const double t = (double) i / rate, beat = std::fmod(t, 0.5);
        const float hit = (float) std::exp(-40.0 * beat) * noise(rng);
        const float tone = (float) (std::exp(-6.0 * beat) * std::sin(6.283185307 * f * t));
        song.setSample(0, i, 0.10f * tone + 0.03f * hit);
        song.setSample(1, i, 0.09f * tone + 0.04f * hit);
    }
    juce::MemoryBlock wav;
    std::unique_ptr<juce::OutputStream> out = std::make_unique<juce::MemoryOutputStream>(wav, false);
    auto writer = juce::WavAudioFormat().createWriterFor(out, juce::AudioFormatWriterOptions{}
        .withSampleRate(rate).withNumChannels(2).withBitsPerSample(16));
    writer->writeFromAudioSampleBuffer(song, 0, song.getNumSamples());
    writer.reset();
    return wav;
}

struct Case { const char* name; int stems; };

void measure(const std::vector<juce::MemoryBlock>& songs, const Case& c, int rate, int block, float tempo, float pitch)
{
    const auto owned = std::make_unique<AudioEngine>();   // too big for the stack
    auto& engine = *owned;
    engine.setNullDeviceOptions(true, true);
    dca_engine_config cfg{};
    cfg.sample_rate = rate;
    cfg.buffer_frames = block;
    cfg.output_channels = 2;
    std::strncpy(cfg.output_type_name, nulldev::kTypeName, sizeof(cfg.output_type_name) - 1);
    const auto error = engine.start(cfg);
    if (error.isNotEmpty()) { std::printf("no engine: %s\n", error.toRawUTF8()); return; }
    {
        std::vector<std::unique_ptr<TransportSource>> sources;
        std::vector<TransportSource*> all;
        const auto open = [&](int i)
        {
            sources.push_back(std::make_unique<TransportSource>(engine));
            sources.back()->openMemory(songs[(size_t) i].getData(), songs[(size_t) i].getSize(), "wav");
            all.push_back(sources.back().get());
        };
        open(0);
        for (int i = 1; i <= c.stems; ++i) open(i);
        for (auto* s : all) engine.setSourceStemGrouped(s, true);
        engine.setStemGroupTempo(tempo);
        engine.setStemGroupPitch(pitch);
        if (c.stems > 0) all[0]->setVolume(0.0f);
        engine.seekSources(all.data(), (int) all.size(), 0.0, true);

        const double tick = 1e6 / (double) juce::Time::getHighResolutionTicksPerSecond();
        const int warm = rate / block, blocks = 10 * rate / block;
        std::vector<double> us;
        us.reserve((size_t) blocks);
        double first = 0.0;
        for (int b = 0; b < warm + blocks; ++b)
        {
            const auto t0 = juce::Time::getHighResolutionTicks();
            nulldev::pump(1);
            const double took = (double) (juce::Time::getHighResolutionTicks() - t0) * tick;
            if (b < warm) first = std::max(first, took);
            else us.push_back(took);
        }
        double total = 0.0;
        for (const double u : us) total += u;
        std::sort(us.begin(), us.end());
        std::printf("%6d %5d  %4.2f %+3.0f  %-16s %7.1f %7.1f %7.1f %7.1f  %7.1f   (%.0f)\n", rate, block, tempo, pitch, c.name,
                    total / blocks, us[(size_t) (blocks * 0.5)], us[(size_t) (blocks * 0.99)], us[(size_t) (blocks * 0.999)],
                    first, block * 1e6 / rate);
        std::fflush(stdout);
    }
    engine.stop();
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juce;
    juce::Process::setPriority(juce::Process::HighPriority);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::puts("us per callback\n  rate block  speed/pitch  case        mean  median     p99   p99.9    start   (block lasts)");
    constexpr Case cases[] = { { "song", 0 }, { "song+4 stems", 4 }, { "song+6 stems", 6 } };
    for (const int rate : { 48000, 96000 })
    {
        std::vector<juce::MemoryBlock> songs;
        for (int i = 0; i < 7; ++i) songs.push_back(music(i, rate));
        for (const int block : { 64, 128, 256, 512 })
            for (int round = 0; round < 2; ++round)
                for (const auto& c : cases) measure(songs, c, rate, block, 0.6f, 0.0f);
        for (const auto& c : cases) measure(songs, c, rate, 64, 0.6f, 2.0f);
        for (const auto& c : cases) measure(songs, c, rate, 64, 1.0f, 0.0f);
    }
    return 0;
}
