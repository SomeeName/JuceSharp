#pragma once

// The one list of file formats every engine decode opens (playback, waveforms,
// device-rate conversion, the decode export, stem separation, render to WAV).
//
// It is registerBasicFormats() as the build configures it (WAV, AIFF, FLAC,
// Ogg Vorbis, then Windows Media for .mp3; Opus and JUCE's own MP3 decoder are
// off, see JUCESHARP_CORE_DEFINITIONS), except that the Windows Media reader
// drops an MP3's encoder priming (DotCharter #1503, Mp3Priming.h). Every site
// shares the list, so playback, the waveform and every export decode agree on
// where an MP3 starts.

#include "Mp3Priming.h"
#include "wem/WemAudioFormat.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <vector>

#if JUCE_USE_OPUS || JUCE_USE_MP3AUDIOFORMAT || ! JUCE_USE_FLAC || ! JUCE_USE_OGGVORBIS || ! JUCE_USE_WINDOWS_MEDIA_FORMAT
 #error "EngineAudioFormats lists registerBasicFormats() by hand: update it with the format flags"
#endif

namespace dcformats
{

// Windows Media, with an MP3's info frame and encoder priming cut off the front
// and its padding off the end. Anything else it opens (WMA, a file with no
// LAME/Xing info) is returned exactly as before.
class GaplessWindowsMediaFormat : public juce::WindowsMediaAudioFormat
{
public:
    juce::AudioFormatReader* createReaderFor(juce::InputStream* stream, bool deleteStreamIfOpeningFails) override
    {
        if (stream == nullptr) return nullptr;
        const auto start = stream->getPosition();
        const auto priming = readPriming(*stream, start);
        stream->setPosition(start);

        auto* reader = juce::WindowsMediaAudioFormat::createReaderFor(stream, deleteStreamIfOpeningFails);
        if (reader == nullptr || priming.skipFrames <= 0) return reader;

        auto length = reader->lengthInSamples - priming.skipFrames;
        if (priming.lengthFrames > 0) length = juce::jmin(length, priming.lengthFrames);
        if (length <= 0) return reader;

        // Windows Media seeks by time and lands some samples off, so a first read at
        // `skipFrames` would start the song a few samples wrong (measured: 8 at
        // 44.1 kHz). Decoding the priming from the start instead leaves the reader
        // exactly at the first real sample, and the next read continues from there
        // without a seek. Runs on the opening thread, never the audio callback.
        juce::AudioBuffer<float> discarded(juce::jmax(1, (int) reader->numChannels), (int) priming.skipFrames);
        reader->read(&discarded, 0, (int) priming.skipFrames, 0, true, true);
        return new juce::AudioSubsectionReader(reader, priming.skipFrames, length, /*deleteSourceWhenDeleted*/ true);
    }

private:
    static dcmp3::Priming readPriming(juce::InputStream& stream, juce::int64 start)
    {
        uint8_t head[10] = {};
        if (stream.read(head, 10) != 10) return {};

        dcmp3::Smpb smpb;
        const auto tag = dcmp3::id3v2Size(head, 10);
        if (tag < 0) return {};
        if (tag > 0)
        {
            // The iTunSMPB comment sits among the tag's frames; cover art can make
            // a tag megabytes long, so only its first MiB is searched.
            std::vector<uint8_t> bytes((size_t) juce::jmin<juce::int64>(tag, 1 << 20));
            std::memcpy(bytes.data(), head, 10);
            const auto want = (int) bytes.size() - 10;
            const auto got = want > 0 ? stream.read(bytes.data() + 10, want) : 0;
            bytes.resize(10 + (size_t) juce::jmax(0, got));
            smpb = dcmp3::findItunSmpb(bytes.data(), bytes.size());
        }

        if (! stream.setPosition(start + tag)) return {};
        uint8_t frame[4096] = {};
        const auto got = stream.read(frame, (int) sizeof(frame));
        if (got <= 0) return {};
        size_t at = 0;
        while (at < (size_t) got && frame[at] == 0) ++at;
        return dcmp3::parseFirstFrame(frame + at, (size_t) got - at, smpb);
    }
};

// registerBasicFormats() with the gapless MP3 reader, plus the native .wem reader
// (ABI v42) when `wem` is set.
inline void registerEngineFormats(juce::AudioFormatManager& fm, bool wem = true)
{
    fm.registerFormat(new juce::WavAudioFormat(), true);
    fm.registerFormat(new juce::AiffAudioFormat(), false);
    fm.registerFormat(new juce::FlacAudioFormat(), false);
    fm.registerFormat(new juce::OggVorbisAudioFormat(), false);
    fm.registerFormat(new GaplessWindowsMediaFormat(), false);
    if (wem) fm.registerFormat(new dcwem::WemAudioFormat(), false);
}

} // namespace dcformats
