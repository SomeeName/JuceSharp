using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v57: stems join a song without moving it (DotCharter #2657). What is heard is proven by the RT gate scenarios
/// <c>RtStemsJoinASongWithoutASkipAtEverySpeed</c>, <c>RtStemsJoinBetweenTwoBlocks</c> and
/// <c>RtStreamedStemsJoinOnceTheyHaveReadAhead</c>. These pin the exports, what they refuse, and the positions.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV57Tests : IDisposable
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
        Assert.True(NativeMethods.ExpectedAbiVersion >= 57u, "the join of stems predates the current version");
    }

    [Theory]
    [InlineData("dca_engine_join_stems")]
    [InlineData("dca_engine_buffer_stems")]
    public void TheExport_IsInTheHeaderAndTheDll(string export)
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

    [NativeAvailableTheory]
    [InlineData(1.0f)]
    [InlineData(0.6f)]
    [InlineData(1.5f)]
    public void Stems_StartWhereTheSongIsRead_AndTheSongPlaysOn(float speed)
    {
        using var engine = NullDevice.CreateEngine(48000);
        engine.StemGroupTempo = speed;
        using var song = Open(engine, 30.0);
        song.Play();
        Assert.True(SpinWait.SpinUntil(() => song.Position.TotalSeconds > 0.2, 5000), "the song didn't start");

        using var stem = Open(engine, 30.0);
        var before = song.Position;
        engine.JoinStems(song, [stem], play: true, muteSong: true);

        Assert.True(song.Position >= before, "the song went back");
        Assert.Equal(0f, song.Volume);
        // Equal in one read is enough: a stem that is off stays off.
        Assert.True(SpinWait.SpinUntil(() => stem.Position > before && stem.Position == song.Position, 5000),
            $"the song is at {song.Position}, the stem at {stem.Position}");
    }

    [NativeAvailableFact]
    public void WithoutPlay_TheStemsWaitAtThePositionOfThePausedSong()
    {
        using var engine = NullDevice.CreateEngine(48000);
        using var song = Open(engine, 4.0);
        using var stem = Open(engine, 4.0);
        using var tooShort = Open(engine, 0.5);
        song.Seek(TimeSpan.FromSeconds(1.5));

        engine.JoinStems(song, [stem, tooShort], play: false, muteSong: false);
        Thread.Sleep(50);

        Assert.Equal(1.5, song.Position.TotalSeconds, 3);
        Assert.Equal(song.Position, stem.Position);
        Assert.Equal(1f, song.Volume);
    }

    [NativeAvailableFact]
    public void ASourceThatDoesntBelongToTheGroup_IsRefused_AndNothingChanges()
    {
        using var engine = NullDevice.CreateEngine(48000);
        using var other = NullDevice.CreateEngine(48000);
        using var song = Open(engine, 4.0);
        using var stem = Open(engine, 4.0);
        using var foreign = Open(other, 4.0);
        using var alone = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");
        song.Seek(TimeSpan.FromSeconds(2));

        foreach (var wrong in new[] { foreign, alone, song })
            Assert.ThrowsAny<Exception>(() => engine.JoinStems(song, [stem, wrong], play: false, muteSong: true));
        Assert.ThrowsAny<Exception>(() => engine.JoinStems(alone, [stem], play: false, muteSong: true));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineJoinStems(nint.Zero, nint.Zero, [nint.Zero], 1, 0, 0));

        Assert.Equal(TimeSpan.Zero, stem.Position);
        Assert.Equal(1f, song.Volume);
        engine.JoinStems(song, [], play: true, muteSong: true);
        Assert.Equal(1f, song.Volume);
    }

    [NativeAvailableFact]
    public void BufferStems_DoesntWaitForStemsInMemory_AndRefusesTheSameSources()
    {
        using var engine = NullDevice.CreateEngine(48000);
        using var song = Open(engine, 4.0);
        using var stem = Open(engine, 4.0);
        using var alone = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(4.0), "wav");
        song.Seek(TimeSpan.FromSeconds(2));

        Assert.True(engine.BufferStems(song, [stem], TimeSpan.Zero));
        Assert.True(engine.BufferStems(song, [], TimeSpan.Zero));
        foreach (var wrong in new[] { alone, song })
            Assert.ThrowsAny<Exception>(() => engine.BufferStems(song, [stem, wrong], TimeSpan.Zero));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineBufferStems(nint.Zero, nint.Zero, [nint.Zero], 1, 0, out _));
        Assert.Equal(TimeSpan.Zero, stem.Position);
    }

    private static JuceAudioSource Open(JuceAudioEngine engine, double seconds)
    {
        var source = engine.OpenMemory(ChartSourceNullDeviceTests.SilentWav(seconds), "wav");
        source.StemGrouped = true;
        return source;
    }
}
