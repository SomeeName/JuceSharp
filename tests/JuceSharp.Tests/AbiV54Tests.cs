using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v54: the time stretcher's own latency (DotCharter #1239). The audible
/// position takes off only the stretcher's ready output, so with a speed change
/// or a pitch shift the playhead ran ahead of the heard song by the audio still
/// inside Rubber Band's analysis window. That the reported latency is exactly
/// what puts the playhead on the heard song is proven by the native RT gate
/// scenarios <c>RtStretcherLatencyMatchesTheHeardSong*</c>, which read the song
/// position back off the rendered output; these pin the export, its refusals and
/// the values a playing source reports.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV54Tests : IDisposable
{
    private const int SampleRate = 48000;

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
        Assert.True(NativeMethods.ExpectedAbiVersion >= 54u, "the stretcher latency predates the current version");
    }

    [Fact]
    public void TheV54Export_IsInTheHeaderAndTheDll()
    {
        const string export = "dca_source_get_stretcher_latency_samples";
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
    public void ANullSource_IsAnInvalidArgument_AndZeroesTheOutput()
    {
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.SourceGetStretcherLatencySamples(nint.Zero, out var samples));
        Assert.Equal(0, samples);
    }

    [NativeAvailableFact]
    public void ASourceThatHasNotPlayed_ReportsNoLatency()
    {
        using var engine = NullDevice.CreateEngine(SampleRate);
        using var src = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(2.0), "wav");
        src.TempoRatio = 0.5f;
        Assert.Equal(0, src.StretcherLatencySamples);
    }

    /// <summary>
    /// Playing at <paramref name="tempo" /> and <paramref name="semitones" />: normal speed
    /// and pitch is a plain pass-through with no latency; anything else runs the stretcher,
    /// whose delay is real (above zero) and bounded: as song time (samples × tempo / rate,
    /// the unit the export counts in) it is about one analysis window, well under a quarter
    /// of a second at any rate.
    /// </summary>
    [NativeAvailableTheory]
    [InlineData(0.1, 0.0)]
    [InlineData(0.5, 0.0)]
    [InlineData(1.0, 0.0)]
    [InlineData(1.5, 0.0)]
    [InlineData(1.0, 3.0)]
    [InlineData(0.5, -2.0)]
    public void APlayingSource_ReportsTheStretcherLatency(double tempo, double semitones)
    {
        using var engine = NullDevice.CreateEngine(SampleRate);
        using var src = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(6.0), "wav");
        src.TempoRatio = (float)tempo;
        src.PitchSemitones = (float)semitones;
        src.Play();

        var min = int.MaxValue;
        var max = 0;
        var deadline = Environment.TickCount64 + 1500;
        var started = Environment.TickCount64 + 300; // let the first blocks run
        while (Environment.TickCount64 < deadline)
        {
            var latency = src.StretcherLatencySamples;
            if (Environment.TickCount64 >= started)
            {
                min = Math.Min(min, latency);
                max = Math.Max(max, latency);
            }
            Thread.Sleep(10);
        }
        src.Pause();

        Assert.True(src.Position.TotalSeconds > 0.0, "the source never played, so the latency reading is vacuous");
        var stretched = Math.Abs(tempo - 1.0) > 1e-6 || Math.Abs(semitones) > 1e-6;
        if (!stretched)
        {
            Assert.Equal(0, max);
            return;
        }

        Assert.True(min > 0, $"the stretcher ran at tempo {tempo}, pitch {semitones} but reported {min} samples of latency");
        var songSeconds = max * tempo / SampleRate;
        Assert.True(songSeconds < 0.25, $"a stretcher latency of {max} samples is {songSeconds:F3} s of song, more than a quarter second");
    }
}
