using System.IO;
using JuceSharp.Interop;

namespace JuceSharp;

/// <summary>Loads one plugin of a VST3 bundle, by its id or by its position in the file.</summary>
internal static class Vst3PluginLoader
{
    /// <param name="engine">The native engine, which the caller keeps alive meanwhile.</param>
    /// <param name="path">The bundle path.</param>
    /// <param name="componentIndex">The position. Not used when there is an id.</param>
    /// <param name="pluginId">The id, or null to go by the position.</param>
    public static JuceAudioPlugin Load(nint engine, string path, int componentIndex, string? pluginId)
    {
        if (!File.Exists(path) && !Directory.Exists(path))
            throw new FileNotFoundException($"VST3 not found at '{path}'.", path);
        nint handle;
        var status = pluginId is null
            ? NativeMethods.PluginLoadVst3Component(engine, path, componentIndex, out handle)
            : NativeMethods.PluginLoadVst3ById(engine, path, pluginId, out handle);
        if (status != NativeMethods.DcaStatus.Ok || handle == nint.Zero)
            throw new JuceAudioException(
                $"plugin_load_vst3 failed for '{path}' {(pluginId is null ? $"component {componentIndex}" : $"plugin {pluginId}")} with {status}.",
                status, "plugin_load_vst3");
        return new JuceAudioPlugin(handle, path, pluginId);
    }
}
