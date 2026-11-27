using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v53: separate levels for the metronome and the clap (DotCharter #1064).
/// That each level reaches only its own clicks in the audio is proven by the
/// native RT gate scenario <c>RtClickGroupGainsAreSeparate</c>, which can read
/// the rendered output; these pin the export, the values it stores and what it
/// refuses.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV53Tests : IDisposable
{
    private readonly NullDeviceScope _scope = new();
    public void Dispose() => _scope.Dispose();

    private static string Header()
        => File.ReadAllText(AbiV37Tests.FindRepoFile("src/JuceSharp.Native/include/dotcharter_audio.h"));

    [Fact]
    public void TheExpectedAbiVersion_MatchesTheHeader()
    {
        var m = Regex.Match(Header(), @"#define\s+DCA_ABI_VERSION\s+(\d+)");
        Assert.True(m.Success, "the header does not define DCA_ABI_VERSION");
        Assert.Equal(NativeMethods.ExpectedAbiVersion, uint.Parse(m.Groups[1].Value));
        Assert.True(NativeMethods.ExpectedAbiVersion >= 53u, "the click levels predate the current version");
    }

    [Fact]
    public void TheClickGroups_MatchTheHeader()
    {
        var header = Header();
        Assert.Matches(@"#define\s+DCA_CLICK_GROUP_METRONOME\s+" + (int)JuceClickGroup.Metronome + @"\b", header);
        Assert.Matches(@"#define\s+DCA_CLICK_GROUP_CLAP\s+" + (int)JuceClickGroup.Clap + @"\b", header);
    }

    [Theory]
    [InlineData("dca_engine_set_click_gain")]
    [InlineData("dca_engine_get_click_gain")]
    public void TheV53Exports_AreInTheHeaderAndTheDll(string export)
    {
        Assert.Contains($"DCA_CALL {export}(", Header(), StringComparison.Ordinal);
        if (!NativeProbe.IsAvailable) { Assert.Skip("native DLL not loadable here"); return; }
        var lib = NativeLibrary.Load(NativeMethods.LibName, typeof(NativeMethods).Assembly, null);
        try
        {
            Assert.True(NativeLibrary.TryGetExport(lib, export, out var addr), $"{export} is not exported by the built juce_sharp.dll.");
            Assert.NotEqual(nint.Zero, addr);
        }
        finally { NativeLibrary.Free(lib); }
    }

    [NativeAvailableFact]
    public void ANullEngine_IsAnInvalidArgument()
    {
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(nint.Zero, 0, 1f));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineGetClickGain(nint.Zero, 0, out var gain));
        Assert.Equal(0f, gain);
    }

    /// <summary>Both groups start at the built-in level, and each keeps its own value.</summary>
    [NativeAvailableFact]
    public void EachGroup_StartsAtOne_AndKeepsItsOwnLevel()
    {
        using var engine = NullDevice.CreateEngine();
        Assert.Equal(1f, engine.GetClickGain(JuceClickGroup.Metronome));
        Assert.Equal(1f, engine.GetClickGain(JuceClickGroup.Clap));

        Assert.True(engine.SetClickGain(JuceClickGroup.Metronome, 0.25f));
        Assert.Equal(0.25f, engine.GetClickGain(JuceClickGroup.Metronome));
        Assert.Equal(1f, engine.GetClickGain(JuceClickGroup.Clap));

        Assert.True(engine.SetClickGain(JuceClickGroup.Clap, 0f));
        Assert.Equal(0f, engine.GetClickGain(JuceClickGroup.Clap));
        Assert.Equal(0.25f, engine.GetClickGain(JuceClickGroup.Metronome));
    }

    [NativeAvailableFact]
    public void BadValues_AreRefused_AndChangeNothing()
    {
        using var engine = NullDevice.CreateEngine();
        var h = engine.NativeHandle;
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(h, 2, 0.5f));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(h, -1, 0.5f));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(h, 0, -0.1f));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(h, 0, 4.5f));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetClickGain(h, 0, float.NaN));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineGetClickGain(h, 2, out _));
        Assert.Equal(1f, engine.GetClickGain(JuceClickGroup.Metronome));
        Assert.False(engine.SetClickGain(JuceClickGroup.Clap, float.NaN));
        Assert.Equal(-1f, engine.GetClickGain((JuceClickGroup)7));
    }
}
