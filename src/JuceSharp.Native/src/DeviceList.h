#pragma once

#include <juce_core/juce_core.h>

#include <vector>

namespace dotcharter
{

/// The devices of one driver type, as the device manager would name them.
struct ListedDevices
{
    juce::String      typeName;
    juce::StringArray names;
    int               defaultIndex = 0;
};

/// Lists the audio devices of this PC on the calling thread, without the null
/// device. Opens no driver.
///
/// On Windows it asks WASAPI and DirectSound itself. JUCE's device types for them
/// can't be used here: each one starts a timer when a device comes or goes, and
/// its callback refills the list on the message thread while this thread reads
/// or deletes the type.
std::vector<ListedDevices> listDevices(bool isInput);

} // namespace dotcharter
