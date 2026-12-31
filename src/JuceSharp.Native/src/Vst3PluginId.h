// Vst3PluginId.h
//
// One .vst3 file can hold several plugins, and their order can change with an update. A plugin is
// therefore saved by an id: the hash JUCE makes of its class id, as eight hex digits. The maker must
// keep the class id, because every other host finds its plugins by it too.
//
// juce_sharp.dll and juce_vst_host.exe both use this file, so that an id means the same in both.
#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

namespace dotcharter {

inline juce::String vst3PluginId(const juce::PluginDescription& desc)
{
    return juce::String::toHexString(desc.uniqueId).paddedLeft('0', 8);
}

/// The position of the plugin with this id, or -1. A caller must never take another plugin instead.
inline int indexOfVst3Plugin(const juce::OwnedArray<juce::PluginDescription>& descs, const juce::String& id)
{
    for (int i = 0; i < descs.size(); ++i)
        if (vst3PluginId(*descs[i]).equalsIgnoreCase(id)) return i;
    return -1;
}

} // namespace dotcharter
