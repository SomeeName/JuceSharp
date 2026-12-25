#pragma once

// Every scan for ASIO devices logs one "found" line per driver, and a running
// app scans every 30 seconds. A driver is only worth a line when the scan before
// didn't have it.

#include <juce_core/juce_core.h>

#include <mutex>

namespace dotcharter
{

class AsioScanLines
{
public:
    /// True for a "found" line about a driver that the scan before found too.
    /// Any thread.
    bool isRepeat(const juce::String& line)
    {
        if (! line.startsWith("ASIO: found ")) return false;
        const std::lock_guard<std::mutex> lock(mutex_);
        // A scan names each driver once, so a name for the second time means that
        // the next scan has started.
        if (current_.contains(line))
        {
            previous_.swapWith(current_);
            current_.clearQuick();
        }
        current_.add(line);
        return previous_.contains(line);
    }

private:
    std::mutex        mutex_;
    juce::StringArray previous_, current_;
};

} // namespace dotcharter
