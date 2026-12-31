using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using JuceSharp.Dsp;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// ABI v58: a fade between two whole rigs (DotCharter #2676). The RT gate scenario
/// <c>RtRigsWithSplitsFadeWithoutAGap</c> does it while the callback runs. These pin the exports, what they refuse and
/// the exact samples.
/// </summary>
[Collection("NativeEngine")]
public sealed class AbiV58Tests : IDisposable
{
    private const int Rate = 48000;
    private const int Block = 480;
    private readonly JuceAudioEngine? _engine;

    public AbiV58Tests()
    {
        if (!NativeProbe.IsAvailable) return;
        _engine = new JuceAudioEngine();
        _engine.Stop(); // the offline render must be the only processor
    }

    public void Dispose() => _engine?.Dispose();

    private static string Header()
        => File.ReadAllText(AbiV37Tests.FindRepoFile("src/JuceSharp.Native/include/dotcharter_audio.h"));

    [Fact]
    public void TheExpectedAbiVersion_MatchesTheHeader()
    {
        var m = Regex.Match(Header(), @"#define\s+DCA_ABI_VERSION\s+(\d+)");
        Assert.True(m.Success, "the header does not define DCA_ABI_VERSION");
        Assert.Equal(NativeMethods.ExpectedAbiVersion, uint.Parse(m.Groups[1].Value));
        Assert.True(NativeMethods.ExpectedAbiVersion >= 58u, "the lanes predate the current version");
    }

    [Theory]
    [InlineData("CLOSED", JuceDspLanes.Closed)]
    [InlineData("OLD", JuceDspLanes.Old)]
    [InlineData("NEW", JuceDspLanes.New)]
    public void TheLanes_HaveTheNumbersOfTheHeader(string name, JuceDspLanes lanes)
        => Assert.Matches($@"#define DCA_DSP_LANES_{name}\s+{(int)lanes}\s", Header());

    [Theory]
    [InlineData("dca_engine_dsp_set_node_lane")]
    [InlineData("dca_engine_dsp_set_lanes_for_player")]
    public void TheExport_IsInTheHeaderAndTheDll(string export)
    {
        Assert.Contains($"DCA_CALL {export}(", Header(), StringComparison.Ordinal);
        if (!NativeProbe.IsAvailable) { Assert.Skip("native DLL not loadable here"); return; }
        var lib = NativeLibrary.Load(NativeMethods.LibName, typeof(NativeMethods).Assembly, null);
        try { Assert.True(NativeLibrary.TryGetExport(lib, export, out _), $"{export} is not exported by the built juce_sharp.dll."); }
        finally { NativeLibrary.Free(lib); }
    }

    [NativeAvailableTheory]
    [InlineData(false, false)]
    [InlineData(false, true)]
    [InlineData(true, false)]
    [InlineData(true, true)]
    public void EachRigSoundsAsIfItWereAlone_AndTheFadeStaysBetweenThem(bool oldSplits, bool newSplits)
    {
        var chain = _engine!.GetDspChain();
        var old = Build(chain, oldSplits, 0f);
        foreach (var id in old) Node(chain, id).Bypass = false;
        Render(chain, 10);
        var alone = Render(chain, 1);

        var next = Build(chain, newSplits, -6f);
        Open(chain, next);
        Assert.Equal(alone, Render(chain, 1));
        Assert.Equal(oldSplits ? 2 : 0, chain.LatencySamples);
        Render(chain, 10);

        chain.SetLanes(JuceDspLanes.New);
        Assert.Equal(newSplits ? 2 : 0, chain.LatencySamples);
        var fade = Render(chain, 1);
        var after = Render(chain, 1);
        using (var edit = chain.BeginEdit())
        {
            foreach (var id in old) chain.RemoveNode(id);
            chain.SetLanes(JuceDspLanes.Closed);
            edit.Commit();
        }

        // The sine repeats in each block.
        Assert.Equal(after, Render(chain, 1));
        Assert.Equal(next, chain.NodeIds());
        Assert.InRange(alone.Max() / after.Max(), 1.98f, 2.01f);
        for (var i = 0; i < Block; i++)
            Assert.InRange(fade[i], Math.Min(alone[i], after[i]) - 1e-5f, Math.Max(alone[i], after[i]) + 1e-5f);
        // A peak of the sine, in the middle of the fade.
        Assert.InRange(fade[300], after[300] + 0.02f, alone[300] - 0.02f);
    }

    [NativeAvailableFact]
    public void AnAbortedEdit_BringsTheLanesBack()
    {
        var chain = _engine!.GetDspChain();
        var old = Build(chain, true, 0f);
        foreach (var id in old) Node(chain, id).Bypass = false;
        var next = Build(chain, true, -6f);
        Open(chain, next);
        chain.SetLanes(JuceDspLanes.New);
        Render(chain, 10);
        var heard = Render(chain, 1);

        using (chain.BeginEdit()) chain.SetLanes(JuceDspLanes.Closed);

        Assert.Equal(heard, Render(chain, 1));
    }

    // The new gain fades in from the dry input, which is 24 dB louder than both rigs.
    [NativeAvailableTheory]
    [InlineData(false)]
    [InlineData(true)]
    public void LanesThatOpenAgainBeforeTheNextBlock_StartWithTheOldRig(bool inOneEdit)
    {
        var chain = _engine!.GetDspChain();
        var old = Build(chain, false, -24f);
        foreach (var id in old) Node(chain, id).Bypass = false;
        var next = Build(chain, false, -24f);
        Open(chain, next);
        chain.SetLanes(JuceDspLanes.New);
        Render(chain, 10);
        var heard = Render(chain, 1);
        var third = Build(chain, false, -24f);

        using (var edit = chain.BeginEdit())
        {
            foreach (var id in old) chain.RemoveNode(id);
            chain.SetLanes(JuceDspLanes.Closed);
            if (inOneEdit) SetLanes(chain, third);
            edit.Commit();
        }

        if (!inOneEdit) Open(chain, third);

        Assert.Equal(heard, Render(chain, 1));
    }

    [NativeAvailableFact]
    public void ClearClosesTheLanes_AndANewSampleRateKeepsThem()
    {
        var chain = _engine!.GetDspChain();
        var old = Build(chain, false, 0f);
        foreach (var id in old) Node(chain, id).Bypass = false;
        Open(chain, Build(chain, true, -6f));
        chain.SetLanes(JuceDspLanes.New);
        Render(chain, 10);
        Render(chain, 10, 44100);
        Assert.InRange(Render(chain, 1, 44100).Max(), 0.12f, 0.13f);

        chain.Clear();
        foreach (var id in Build(chain, false, 0f)) Node(chain, id).Bypass = false;
        Render(chain, 10);

        Assert.InRange(Render(chain, 1).Max(), 0.24f, 0.26f);
    }

    [NativeAvailableFact]
    public void WrongArguments_AreRefused()
    {
        var chain = _engine!.GetDspChain();
        var id = chain.AddNode("gain").Id;

        Assert.ThrowsAny<Exception>(() => chain.SetNodeLane(id, 2));
        Assert.ThrowsAny<Exception>(() => chain.SetNodeLane(id, -1));
        Assert.ThrowsAny<Exception>(() => chain.SetNodeLane(987654, 1));
        Assert.ThrowsAny<Exception>(() => chain.SetLanes((JuceDspLanes)3));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineDspSetNodeLane(nint.Zero, id, 1));
        Assert.Equal(NativeMethods.DcaStatus.InvalidArg, NativeMethods.EngineDspSetLanesForPlayer(nint.Zero, 0, 0));
        chain.SetNodeLane(id, 1);
        chain.SetLanes(JuceDspLanes.Closed);
    }

    private static JuceDspNode Node(JuceDspChain chain, int id) => chain.TryGetNode(id, out var node) ? node : throw new ArgumentException($"no node {id}");

    private static void Open(JuceDspChain chain, int[] next)
    {
        using var edit = chain.BeginEdit();
        SetLanes(chain, next);
        edit.Commit();
    }

    private static void SetLanes(JuceDspChain chain, int[] next)
    {
        foreach (var id in next)
        {
            chain.SetNodeLane(id, 1);
            Node(chain, id).Bypass = false;
        }

        chain.SetLanes(JuceDspLanes.Old);
    }

    // With a split, one branch is 2 samples late and the merger has to wait for it.
    private static int[] Build(JuceDspChain chain, bool splits, float gainDb)
    {
        var rig = new List<JuceDspNode>();
        if (splits)
        {
            rig.Add(chain.AddNodeBypassed("splitter"));
            rig.Add(chain.AddNodeBypassed("tapestop"));
            rig[^1].Branch = 2;
            rig.Add(chain.AddNodeBypassed("merger"));
        }

        rig.Add(chain.AddNodeBypassed("gain"));
        rig[^1].SetParam("gainDb", gainDb);
        return [.. rig.Select(n => n.Id)];
    }

    private static float[] Render(JuceDspChain chain, int blocks, int rate = Rate)
    {
        var left = new float[Block];
        for (var b = 0; b < blocks; b++)
        {
            for (var i = 0; i < Block; i++) left[i] = 0.25f * MathF.Sin(2 * MathF.PI * 2 * i / Block);
            var right = left.ToArray();
            chain.ProcessOffline(left, right, rate, left, right);
        }

        return left;
    }
}
