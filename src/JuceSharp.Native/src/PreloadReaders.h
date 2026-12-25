#pragma once

// More readers for one song, so several threads can decode it (PreloadSegments.h).
// Load threads only.

#include <juce_audio_formats/juce_audio_formats.h>

#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

namespace dotcharter::preload
{

/// Lets a jump into the middle of a file give up. libFLAC guesses a position from
/// the average bit rate, and close before a sound that ends a long silence it can
/// need thousands of guesses, up to two seconds. A jump to some seconds earlier is
/// quick then (SegmentedDecode).
/// Only for the jump: after it a reader has to get everything one reader gets.
struct JumpLimit
{
    /// Most jumps need 3 to 100. This many take about 20 ms.
    static constexpr int kSeeks = 100;

    int  seeksLeft = std::numeric_limits<int>::max();
    bool gaveUp    = false;
};

/// A stream that is at its end for good once the limit is used up.
class JumpLimitedStream final : public juce::InputStream
{
public:
    /// `limit` must outlive the stream.
    JumpLimitedStream(std::unique_ptr<juce::InputStream> inner, JumpLimit& limit) : inner_(std::move(inner)), limit_(limit) {}

    juce::int64 getTotalLength() override { return inner_->getTotalLength(); }
    juce::int64 getPosition() override    { return inner_->getPosition(); }
    bool isExhausted() override           { return limit_.gaveUp || inner_->isExhausted(); }
    int  read(void* dst, int n) override  { return limit_.gaveUp ? 0 : inner_->read(dst, n); }
    bool setPosition(juce::int64 to) override
    {
        if (limit_.seeksLeft != std::numeric_limits<int>::max() && --limit_.seeksLeft < 0) limit_.gaveUp = true;
        return ! limit_.gaveUp && inner_->setPosition(to);
    }

private:
    std::unique_ptr<juce::InputStream> inner_;
    JumpLimit& limit_;
};

/// Opens the song once more, for one thread. Empty for formats that must stay on
/// one thread.
struct OpenAgain
{
    using Reader = std::unique_ptr<juce::AudioFormatReader>;

    OpenAgain() = default;

    /// `openIt` takes a JumpLimit& that outlives the reader, or nothing.
    template <typename Open, typename = std::enable_if_t<std::is_invocable_r_v<Reader, Open&> || std::is_invocable_r_v<Reader, Open&, JumpLimit&>>>
    OpenAgain(Open openIt, bool seeksAreExact = false) : exactSeeks(seeksAreExact)
    {
        if constexpr (std::is_invocable_r_v<Reader, Open&, JumpLimit&>) open = std::move(openIt);
        else open = [inner = std::move(openIt)](JumpLimit&) mutable -> Reader { return inner(); };
    }

    std::function<Reader(JumpLimit&)> open;
    /// A read depends on its position alone, never on the reads before it.
    bool exactSeeks = false;
};

/// Whether a FLAC file says how long it is. When it doesn't, JUCE's reader decodes
/// the whole file to find out, each time it is opened.
inline bool flacSaysItsLength(juce::InputStream& stream)
{
    // "fLaC", 4 bytes of block header, then STREAMINFO: JUCE uses the low 32 bits
    // of the frame count, which are its bytes 14 to 17.
    juce::uint8 start[26] = {};
    return stream.read(start, (int) sizeof(start)) == (int) sizeof(start)
        && std::memcmp(start, "fLaC", 4) == 0
        && (start[22] | start[23] | start[24] | start[25]) != 0;
}

/// How to open the song of `reader` again. MP3 goes through Windows Media, whose
/// reader belongs to one thread, so it gets nothing.
inline OpenAgain moreReaders(const juce::AudioFormatReader& reader, juce::AudioFormatManager& formats,
                             std::function<std::unique_ptr<juce::InputStream>()> openStream)
{
    const auto name = reader.getFormatName();
    const bool wav = name == juce::WavAudioFormat().getFormatName(), flac = name == juce::FlacAudioFormat().getFormatName();
    if (! wav && ! flac && name != juce::OggVorbisAudioFormat().getFormatName()) return {};
    if (flac)
    {
        const auto stream = openStream();
        if (stream == nullptr || ! flacSaysItsLength(*stream)) return {};
    }
    for (int i = 0; i < formats.getNumKnownFormats(); ++i)
        if (auto* format = formats.getKnownFormat(i); format->getFormatName() == name)
            return { [format, flac, openStream = std::move(openStream)](JumpLimit& limit)
                     {
                         auto stream = openStream();
                         if (flac && stream != nullptr) stream = std::make_unique<JumpLimitedStream>(std::move(stream), limit);
                         return std::unique_ptr<juce::AudioFormatReader>(
                             stream != nullptr ? format->createReaderFor(stream.release(), true) : nullptr);
                     },
                     wav };
    return {};
}

} // namespace dotcharter::preload
