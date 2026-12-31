using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v59: a plugin of a VST3 file is loaded by its id (DotCharter #2516). The host program lists the ids, see
/// <see cref="VstHostPluginListTests" />.
/// </summary>
[System.Runtime.Versioning.SupportedOSPlatform("windows")]
[Collection("NativeEngine")]
public sealed class AbiV59Tests
{
    private static string Header()
        => File.ReadAllText(AbiV37Tests.FindRepoFile("src/JuceSharp.Native/include/dotcharter_audio.h"));

    [Fact]
    public void TheExpectedAbiVersion_MatchesTheHeader()
    {
        var m = Regex.Match(Header(), @"#define\s+DCA_ABI_VERSION\s+(\d+)");
        Assert.True(m.Success, "the header does not define DCA_ABI_VERSION");
        Assert.Equal(NativeMethods.ExpectedAbiVersion, uint.Parse(m.Groups[1].Value));
        Assert.True(NativeMethods.ExpectedAbiVersion >= 59u, "the plugin id predates the current version");
    }

    [Fact]
    public void TheExport_IsInTheHeaderAndTheDll()
    {
        Assert.Contains("DCA_CALL dca_plugin_load_vst3_by_id(", Header(), StringComparison.Ordinal);
        if (!NativeProbe.IsAvailable) { Assert.Skip("native DLL not loadable here"); return; }
        var lib = NativeLibrary.Load(NativeMethods.LibName, typeof(NativeMethods).Assembly, null);
        try { Assert.True(NativeLibrary.TryGetExport(lib, "dca_plugin_load_vst3_by_id", out _)); }
        finally { NativeLibrary.Free(lib); }
    }

    [NativeAvailableFact]
    public void BadArgumentsAreRefused()
    {
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.PluginLoadVst3ById(0, "x.vst3", "00000001", out var plugin));
        Assert.Equal(0, plugin);
        using var engine = new JuceAudioEngine();
        Assert.Throws<ArgumentException>(() => engine.LoadPlugin("x.vst3", " "));
        Assert.Throws<FileNotFoundException>(() => engine.LoadPlugin("x.vst3", "00000001"));
    }

    /// <summary>The first plugin has 2 ms of latency and the third one 10 samples, so that a mix-up is seen.</summary>
    [NativeAvailableFact]
    public void TheIdPicksThePlugin_AndAnUnknownOneIsAnError()
    {
        var file = VstHostPluginListTests.RequireSuite();
        var ids = VstHostPluginListTests.IdsOf(file);
        using var engine = new JuceAudioEngine(new JuceEngineConfig
        {
            OutputTypeName = NullDevice.TypeName, EnableNullDevice = true, SampleRate = 48000, BufferFrames = 256,
        });

        using (var first = engine.LoadPlugin(file, ids[0]))
        {
            first.AttachToInput(0);
            Assert.Equal(96, first.LatencySamples);
            Assert.Equal(ids[0], first.PluginId);
        }

        using (var third = engine.LoadPlugin(file, ids[2].ToUpperInvariant()))
        {
            third.AttachToInput(0);
            Assert.Equal(10, third.LatencySamples);
        }

        using (var old = engine.LoadPlugin(file)) Assert.Null(old.PluginId);
        var error = Assert.Throws<JuceAudioException>(() => engine.LoadPlugin(file, "00000001"));
        Assert.Equal(JuceAudioStatus.NotFound, error.Status);
    }
}
