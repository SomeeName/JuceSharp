#pragma once

// Where an MP3's audio really starts, read from its LAME/Xing info frame or an
// iTunes iTunSMPB comment (DotCharter #1503).
//
// JUCE's Windows Media reader plays the info frame as one frame of silence and
// keeps the encoder's priming, so a LAME MP3 played 1,729 samples late at
// 44.1 kHz (1,153 at 22.05 kHz). These rules give how many frames of that decode
// to drop, measured against a WAV of the same click track:
//   * LAME tag with the encoder delay: skip = info frame + delay + 1, and the
//     real length is frames * samplesPerFrame - delay - padding.
//   * iTunSMPB (its delay counts the decoder's 529 samples, as ffmpeg does):
//     skip = info frame (if any) + delay - 528, length from the comment.
//   * an info frame with no delay in it: skip the info frame alone.
//   * nothing: the file does not say where its audio starts, keep it as it is.
// The app has the same parse in C# (DotCharter.Services/Import/Audio/Mp3Priming.cs)
// for the one-time shift of charts timed against the old decode: change both together.
//
// Pure byte parsing, no JUCE, no allocation beyond the caller's buffers.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace dcmp3
{

struct Priming
{
    int64_t skipFrames   = 0;  // frames to drop from the front of the decode
    int64_t lengthFrames = -1; // the real length, or -1 when unknown
};

// The decoder delay Windows Media already removes itself (ffmpeg counts 529).
constexpr int kWindowsMediaDecoderDelay = 528;

inline uint32_t readBe32(const uint8_t* p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

// A 28-bit ID3 "syncsafe" size, or -1 when a byte has its top bit set.
inline int64_t syncSafe(const uint8_t* p)
{
    if (((p[0] | p[1] | p[2] | p[3]) & 0x80) != 0) return -1;
    return ((int64_t) p[0] << 21) | ((int64_t) p[1] << 14) | ((int64_t) p[2] << 7) | (int64_t) p[3];
}

// The size in bytes of an ID3v2 tag at the start of the file (header, body,
// footer), 0 when there is none, -1 when the header is broken.
inline int64_t id3v2Size(const uint8_t* head, size_t n)
{
    if (n < 10 || head[0] != 'I' || head[1] != 'D' || head[2] != '3') return 0;
    const auto body = syncSafe(head + 6);
    if (body < 0) return -1;
    return 10 + body + ((head[5] & 0x10) != 0 ? 10 : 0);
}

struct Smpb
{
    bool    found  = false;
    int64_t delay  = 0;
    int64_t length = 0;
};

// The ASCII characters of a COMM frame's text, BOMs dropped, terminators kept as NULs.
inline std::string commentAscii(const uint8_t* p, size_t n, bool wide)
{
    std::string out;
    if (! wide)
    {
        out.assign((const char*) p, n);
        return out;
    }
    bool bigEndian = false;
    for (size_t i = 0; i + 1 < n; i += 2)
    {
        if (p[i] == 0xFF && p[i + 1] == 0xFE) { bigEndian = false; continue; }
        if (p[i] == 0xFE && p[i + 1] == 0xFF) { bigEndian = true;  continue; }
        out.push_back((char) (bigEndian ? p[i + 1] : p[i]));
    }
    return out;
}

inline Smpb parseComment(const uint8_t* body, size_t n)
{
    Smpb r;
    if (n < 5) return r;
    const auto text = commentAscii(body + 4, n - 4, body[0] == 1 || body[0] == 2);
    const auto split = text.find('\0');
    if (split == std::string::npos || text.compare(0, split, "iTunSMPB") != 0) return r;

    // " 00000000 00000840 000001C0 0000000000ABCDEF ...": fields 1 (delay), 2 (padding), 3 (length).
    std::string fields[4];
    int count = 0;
    std::string current;
    for (size_t i = split + 1; i <= text.size() && count < 4; ++i)
    {
        const char c = i < text.size() ? text[i] : ' ';
        if (c == ' ' || c == '\0')
        {
            if (! current.empty()) fields[count++] = current;
            current.clear();
        }
        else
        {
            current.push_back(c);
        }
    }
    if (count < 4) return r;
    char* end = nullptr;
    const auto delay = std::strtoll(fields[1].c_str(), &end, 16);
    if (end == fields[1].c_str() || *end != '\0') return r;
    const auto length = std::strtoll(fields[3].c_str(), &end, 16);
    if (end == fields[3].c_str() || *end != '\0') return r;
    r.found = true;
    r.delay = delay;
    r.length = length;
    return r;
}

// The iTunSMPB comment in an ID3v2.2/2.3/2.4 tag (the whole tag, header first).
inline Smpb findItunSmpb(const uint8_t* tag, size_t n)
{
    Smpb none;
    if (n < 10) return none;
    const int major = tag[3];
    const int flags = tag[5];
    // Unsynchronised or extended-header tags are rare enough to read as "no comment".
    if (major < 2 || major > 4 || (flags & 0xC0) != 0) return none;
    const size_t idLength     = major == 2 ? 3 : 4;
    const size_t headerLength = major == 2 ? 6 : 10;
    size_t at = 10;
    while (at + headerLength <= n && tag[at] != 0)
    {
        int64_t size = 0;
        if (major == 2)      size = ((int64_t) tag[at + 3] << 16) | ((int64_t) tag[at + 4] << 8) | tag[at + 5];
        else if (major == 3) size = (int64_t) readBe32(tag + at + 4);
        else                 size = syncSafe(tag + at + 4);
        if (size <= 0 || at + headerLength + (size_t) size > n) return none;
        const bool comment = (idLength == 3 && std::memcmp(tag + at, "COM", 3) == 0)
                          || (idLength == 4 && std::memcmp(tag + at, "COMM", 4) == 0);
        if (comment && size <= 1024)
        {
            const auto smpb = parseComment(tag + at + headerLength, (size_t) size);
            if (smpb.found) return smpb;
        }
        at += headerLength + (size_t) size;
    }
    return none;
}

inline bool isLameEncoder(const uint8_t* p)
{
    return std::memcmp(p, "LAME", 4) == 0 || std::memcmp(p, "Lavf", 4) == 0 || std::memcmp(p, "Lavc", 4) == 0;
}

// The priming in the first audio frame `f` (zero padding before it already
// skipped), with `smpb` from the ID3 tag if any.
inline Priming parseFirstFrame(const uint8_t* f, size_t n, const Smpb& smpb)
{
    Priming none;
    if (n < 4 || f[0] != 0xFF || (f[1] & 0xE0) != 0xE0) return none;
    const int version   = (f[1] >> 3) & 3; // 0 = MPEG 2.5, 2 = MPEG 2, 3 = MPEG 1
    const int layer     = (f[1] >> 1) & 3; // 1 = Layer III
    const int bitrate   = f[2] >> 4;
    const int rateIndex = (f[2] >> 2) & 3;
    if (version == 1 || layer != 1 || bitrate == 0 || bitrate == 15 || rateIndex == 3) return none;

    const bool mpeg1        = version == 3;
    const int frameSamples  = mpeg1 ? 1152 : 576;
    const bool mono         = (f[3] >> 6) == 3;
    const size_t xing       = 4 + (size_t) (mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17));

    const bool hasInfo = n >= xing + 8
                      && (std::memcmp(f + xing, "Xing", 4) == 0 || std::memcmp(f + xing, "Info", 4) == 0);
    int64_t frames = -1;
    bool hasDelay = false;
    int64_t delay = 0, padding = 0;
    if (hasInfo)
    {
        const auto flags = readBe32(f + xing + 4);
        size_t p = xing + 8;
        if ((flags & 1) != 0 && n >= p + 4)
        {
            frames = (int64_t) readBe32(f + p);
            p += 4;
        }
        if ((flags & 2) != 0) p += 4;
        if ((flags & 4) != 0) p += 100;
        if ((flags & 8) != 0) p += 4;
        if (n >= p + 24 && isLameEncoder(f + p))
        {
            hasDelay = true;
            delay   = ((int64_t) f[p + 21] << 4) | (f[p + 22] >> 4);
            padding = ((int64_t) (f[p + 22] & 0x0F) << 8) | f[p + 23];
        }
    }

    const int64_t infoFrame = hasInfo ? frameSamples : 0;
    Priming r;
    if (hasDelay)
    {
        r.skipFrames = infoFrame + delay + 1;
        const auto length = frames > 0 ? frames * frameSamples - delay - padding : -1;
        r.lengthFrames = length > 0 ? length : -1;
        return r;
    }
    if (smpb.found)
    {
        const auto skip = infoFrame + smpb.delay - kWindowsMediaDecoderDelay;
        if (skip <= 0) return none;
        r.skipFrames = skip;
        r.lengthFrames = smpb.length > 0 ? smpb.length : -1;
        return r;
    }
    if (hasInfo) r.skipFrames = infoFrame;
    return r;
}

} // namespace dcmp3
