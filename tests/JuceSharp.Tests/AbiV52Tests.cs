using System;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v52: reopen the current device in place after a replug (DotCharter #1055).
/// A real unplug cannot happen in a test, so these pin what can be seen on the
/// null device: the device really closes and opens again (the render clock
/// restarts from zero, and runs afterwards), the engine's own state stays, and
/// the refusals come back as a plain false.
/// </summary>
[Collection("NullDevice")]
public sealed class AbiV52Tests : IDisposable
{
    private const string ReopenedLine = "[reopen] device reopened in place";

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
        Assert.True(NativeMethods.ExpectedAbiVersion >= 52u, "reopening in place predates the current version");
    }

    [Fact]
    public void TheV52Export_IsInTheHeaderAndTheDll()
    {
        const string export = "dca_engine_reopen_device";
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
        => Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineReopenDevice(nint.Zero));

    /// <summary>
    /// The device closes and opens again on the SAME engine: the render clock,
    /// which only goes back to zero when a NEW device session starts, restarts;
    /// the rate is the one the setup asked for; the callback runs again; and a
    /// setting made before the reopen is still there. Without the close the
    /// setup looks unchanged, nothing reopens and the clock keeps counting.
    /// </summary>
    [NativeAvailableFact]
    public void Reopen_StartsANewDeviceSession_AndKeepsTheEngineState()
    {
        var logger = new CapturingLogger();
        using var engine = new JuceAudioEngine(new JuceEngineConfig
        {
            OutputTypeName = NullDevice.TypeName,
            SampleRate     = 48000,
            BufferFrames   = 480,
        }, logger);
        Assert.True(engine.TrySetChartRouteMask(0, 0b11u));

        // Half a second of audio, far more than a reopen takes.
        var before = WaitForClockToReach(engine, 24000, "before the reopen");
        Assert.Equal(JuceDeviceReopenResult.Reopened, engine.ReopenDevice());
        var after = WaitForClockToReach(engine, 0, "after the reopen");
        Assert.True(after < before,
            $"the render clock did not restart ({before} frames before, {after} after): no new device session started");

        Assert.Contains(logger.Records.ToArray(), r => r.Message.Contains(ReopenedLine, StringComparison.Ordinal));
        Assert.Equal(48000, engine.SampleRate);
        Assert.Equal(480, engine.BufferFrames);
        WaitForClockToReach(engine, after + 1, "after the reopen");
        Assert.Equal(0b11u, engine.GetChartRouteMask(0));

        // A second reopen works the same way (nothing was left half open).
        before = WaitForClockToReach(engine, 24000, "before the second reopen");
        Assert.Equal(JuceDeviceReopenResult.Reopened, engine.ReopenDevice());
        Assert.True(WaitForClockToReach(engine, 0, "after the second reopen") < before);
    }

    [Theory]
    [InlineData(0, JuceDeviceReopenResult.Reopened)]          // DCA_OK
    [InlineData(8, JuceDeviceReopenResult.OtherDeviceOpened)] // DCA_ERR_NOT_FOUND: another device opened
    [InlineData(3, JuceDeviceReopenResult.NotOpened)]         // DCA_ERR_DEVICE
    [InlineData(1, JuceDeviceReopenResult.NotOpened)]         // DCA_ERR_INVALID_ARG
    public void TheStatus_MapsToTheResult(int status, JuceDeviceReopenResult expected)
        => Assert.Equal(expected, JuceAudioEngine.ToReopenResult((NativeMethods.DcaStatus)status));

    /// <summary>A stopped engine has lost its callback and its sources for good: refuse.</summary>
    [NativeAvailableFact]
    public void AStoppedEngine_IsRefused()
    {
        using var engine = NullDevice.CreateEngine();
        engine.Stop();
        Assert.Equal(JuceDeviceReopenResult.NotOpened, engine.ReopenDevice());
    }

    // Waits until the render clock is readable and at least minFrames, and
    // returns that reading.
    private static long WaitForClockToReach(JuceAudioEngine engine, long minFrames, string when)
    {
        var deadline = Environment.TickCount64 + 3000;
        while (Environment.TickCount64 < deadline)
        {
            if (engine.TryGetRenderClock(out var frames, out _) && frames >= minFrames) return frames;
            Thread.Sleep(5);
        }
        Assert.Fail($"the null device's render clock did not reach {minFrames} frames {when}");
        return 0;
    }
}
