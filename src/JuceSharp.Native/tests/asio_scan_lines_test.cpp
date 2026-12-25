// A driver gets one "found" line in the log, not one per scan (AsioScanLines.h).

#include "AsioScanLines.h"

#include <iostream>

static int failures = 0;

/// Feeds one scan and checks which drivers it logs.
static void scan(dotcharter::AsioScanLines& lines, const juce::StringArray& drivers, const juce::StringArray& expected,
                 const char* what)
{
    juce::StringArray logged;
    for (const auto& d : drivers)
        if (! lines.isRepeat("ASIO: found " + d)) logged.add(d);
    if (logged == expected) return;
    std::cerr << "FAIL: " << what << ": logged " << logged.joinIntoString(", ") << '\n';
    ++failures;
}

int main()
{
    dotcharter::AsioScanLines lines;
    scan(lines, { "A", "B", "C" }, { "A", "B", "C" }, "the first scan");
    scan(lines, { "A", "B", "C" }, {}, "the same drivers");
    scan(lines, { "A", "B", "N", "C" }, { "N" }, "a new driver");
    scan(lines, { "B", "C" }, {}, "two drivers less");
    scan(lines, { "B", "C" }, {}, "still two drivers less");
    scan(lines, { "A", "B", "C" }, { "A" }, "a driver that came back");
    if (lines.isRepeat("ASIO: opening") || lines.isRepeat("ASIO: opening"))
    {
        std::cerr << "FAIL: another line was taken for a scan line\n";
        ++failures;
    }
    if (failures == 0) std::cout << "asio_scan_lines: all passed\n";
    return failures == 0 ? 0 : 1;
}
