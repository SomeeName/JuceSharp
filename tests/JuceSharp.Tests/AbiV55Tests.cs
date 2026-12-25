using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v55: several sources seek between two audio blocks (DotCharter #2198). That no block runs in the
/// middle is proven by the RT gate scenario <c>RtSeekOfSeveralSourcesKeepsThemTogether</c>; these pin the
/// export, its refusals and what the wrapper does with it.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV55Tests : IDisposable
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
        Assert.True(NativeMethods.ExpectedAbiVersion >= 55u, "the seek of several sources predates the current version");
    }

    [Fact]
    public void TheV55Export_IsInTheHeaderAndTheDll()
    {
        const string export = "dca_engine_seek_sources";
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
    public void SeekTogether_MovesEverySource_AndStartsThemOnlyWhenAsked()
    {
        using var engine = NullDevice.CreateEngine(48000);
        using var song = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");
        using var stem = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");

        engine.SeekTogether([song, stem], TimeSpan.FromSeconds(1.5), play: false);
        Assert.Equal(1.5, song.Position.TotalSeconds, 3);
        Assert.Equal(1.5, stem.Position.TotalSeconds, 3);
        Thread.Sleep(50);
        Assert.Equal(1.5, song.Position.TotalSeconds, 3);

        engine.SeekTogether([song, stem], TimeSpan.FromSeconds(0.5), play: true);
        Assert.True(SpinWait.SpinUntil(() => song.Position.TotalSeconds > 0.5 && stem.Position.TotalSeconds > 0.5, 5000),
            "the sources didn't start");
    }

    [NativeAvailableFact]
    public void ASourceOfAnotherEngine_IsRefused_AndNothingMoves()
    {
        using var engine = NullDevice.CreateEngine(48000);
        using var other = NullDevice.CreateEngine(48000);
        using var mine = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");
        using var foreign = other.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");

        Assert.ThrowsAny<Exception>(() => engine.SeekTogether([mine, foreign], TimeSpan.FromSeconds(2), play: false));
        Assert.Equal(TimeSpan.Zero, mine.Position);
    }

    [NativeAvailableFact]
    public void NoSources_IsNoCall()
    {
        using var engine = NullDevice.CreateEngine(48000);
        engine.SeekTogether([], TimeSpan.FromSeconds(1), play: true);
    }
}
