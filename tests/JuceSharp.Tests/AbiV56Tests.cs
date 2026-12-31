using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v56: the guitar's level after the rig (DotCharter #2488). What it does to the
/// sound is proven by the native RT gate scenarios <c>RtGuitarGainIsAfterTheRig</c> and
/// <c>RtGuitarGainLeavesTheChartSoundAlone</c>, which read the rendered output. These
/// pin the export and what it refuses.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV56Tests : IDisposable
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
        Assert.True(NativeMethods.ExpectedAbiVersion >= 56u, "the guitar's level predates the current version");
    }

    [Fact]
    public void TheExport_IsInTheHeaderAndTheDll()
    {
        const string export = "dca_engine_set_guitar_gain";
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
        => Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetGuitarGain(nint.Zero, 1f));

    [NativeAvailableFact]
    public void OnlyGainsFromZeroToFour_AreAccepted()
    {
        using var engine = NullDevice.CreateEngine();
        var h = engine.NativeHandle;
        foreach (var good in new[] { 0f, 1f, 4f }) Assert.Equal(NativeMethods.DcaStatus.Ok, NativeMethods.EngineSetGuitarGain(h, good));
        foreach (var bad in new[] { -0.1f, 4.1f, float.NaN, float.PositiveInfinity })
        {
            Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineSetGuitarGain(h, bad));
        }
    }
}
