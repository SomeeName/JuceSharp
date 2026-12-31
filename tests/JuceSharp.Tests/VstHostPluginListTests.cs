using System;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Linq;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// The real <c>juce_vst_host.exe</c> with <c>DcTestSuite.vst3</c>, a file with two effects and an instrument: it lists
/// them, loads one by its id, and reports each change of a latency (DotCharter #2516, #2517).
/// </summary>
[System.Runtime.Versioning.SupportedOSPlatform("windows")]
[Collection("NativeEngine")]
public sealed class VstHostPluginListTests
{
    // Only so that a hang fails with a message.
    private static readonly TimeSpan Deadlock = TimeSpan.FromSeconds(90);

    [NativeAvailableFact]
    public void TheChildListsEveryPluginOfTheFile()
    {
        using var child = new Child();
        var plugins = child.Ask("list", ("path", RequireSuite())).GetProperty("plugins").EnumerateArray().ToList();

        Assert.Equal(["DcTestQuarter", "DcTestSynth", "DcTestShifting"], plugins.Select(p => p.GetProperty("name").GetString()));
        Assert.Equal([false, true, false], plugins.Select(p => p.GetProperty("instrument").GetBoolean()));
        Assert.All(plugins, p => Assert.Equal("JuceSharp Tests", p.GetProperty("vendor").GetString()));
        Assert.All(plugins, p => Assert.Matches("^[0-9a-f]{8}$", p.GetProperty("id").GetString()));
        Assert.Equal(3, plugins.Select(p => p.GetProperty("id").GetString()).Distinct().Count());
        // Saved in projects, so it must never change.
        Assert.Equal(IdsOf(RequireSuite()), plugins.Select(p => p.GetProperty("id").GetString()));

        Assert.False(child.Ask("list", ("path", @"C:\no\such.vst3")).GetProperty("ok").GetBoolean());
    }

    [NativeAvailableFact]
    public void AnIdLoadsItsPlugin_NoIdTheFirst_AndAnUnknownIdNone()
    {
        var file = RequireSuite();
        var ids = IdsOf(file);
        using var child = new Child();

        var third = child.Ask("load", ("slot", "a"), ("path", file), ("plugin", ids[2]));
        Assert.Equal(("DcTestShifting", ids[2]), (third.GetProperty("name").GetString(), third.GetProperty("plugin").GetString()));
        var old = child.Ask("load", ("slot", "b"), ("path", file));
        Assert.Equal(("DcTestQuarter", ids[0]), (old.GetProperty("name").GetString(), old.GetProperty("plugin").GetString()));

        var gone = child.Ask("load", ("slot", "c"), ("path", file), ("plugin", "00000001"));
        Assert.False(gone.GetProperty("ok").GetBoolean());
        Assert.True(gone.GetProperty("missing").GetBoolean());
        Assert.False(child.Ask("getState", ("slot", "c")).GetProperty("ok").GetBoolean());
    }

    /// <summary>
    /// The last change comes without a command, while the child only waits. Its event used to be held back until the
    /// next command.
    /// </summary>
    [NativeAvailableFact]
    public void ALatencyIsReportedAfterPrepare_AfterTheState_AndWhenThePluginChangesIt()
    {
        var file = RequireSuite();
        using var child = new Child();
        Assert.Equal(96, child.Ask("load", ("slot", "a"), ("path", file)).GetProperty("latency").GetInt32());
        Assert.Equal(10, child.Ask("load", ("slot", "b"), ("path", file), ("plugin", IdsOf(file)[2])).GetProperty("latency").GetInt32());

        var latencies = child.Ask("prepare", ("sr", 96000), ("block", 256)).GetProperty("latencies");
        Assert.Equal((192, 10), (latencies.GetProperty("a").GetInt32(), latencies.GetProperty("b").GetInt32()));

        var state = child.Ask("getState", ("slot", "b")).GetProperty("state").GetString()!;
        Assert.True(child.Ask("setState", ("slot", "b"), ("state", state)).GetProperty("ok").GetBoolean());

        JsonElement last;
        do last = child.Next("latencyChanged");
        while (last.GetProperty("slot").GetString() != "b" || last.GetProperty("latency").GetInt32() != 480);
        Assert.Equal(96000, last.GetProperty("sr").GetInt32());
    }

    /// <summary>
    /// An event can overtake the reply to prepare or setState, which then has an older latency. So the child sends the
    /// latency again after each of these replies, even if it didn't change.
    /// </summary>
    [NativeAvailableFact]
    public void AfterAReplyWithALatency_TheLatencyIsSentAgain()
    {
        var file = RequireSuite();
        using var child = new Child();
        Assert.Equal(96, child.Ask("load", ("slot", "a"), ("path", file)).GetProperty("latency").GetInt32());

        Assert.True(child.Ask("prepare", ("sr", 48000), ("block", 256)).GetProperty("ok").GetBoolean());
        Assert.Equal(96, child.Next("latencyChanged").GetProperty("latency").GetInt32());

        var state = child.Ask("getState", ("slot", "a")).GetProperty("state").GetString()!;
        Assert.True(child.Ask("setState", ("slot", "a"), ("state", state)).GetProperty("ok").GetBoolean());
        Assert.Equal(96, child.Next("latencyChanged").GetProperty("latency").GetInt32());
    }

    [NativeAvailableTheory]
    [InlineData("Crash")]
    [InlineData("Hang")]
    public void AFileThatEndsOrBlocksTheChild_GetsNoAnswer(string kind)
    {
        var folder = Directory.CreateTempSubdirectory("dcvst").FullName;
        try
        {
            var file = Path.Combine(folder, kind + ".vst3");
            File.Copy(RequireSuite(), file);
            using (var child = new Child())
            {
                child.Send("list", ("path", file));
                if (kind == "Crash") Assert.True(child.Process.WaitForExit(Deadlock), "the child still runs");
                else Assert.False(child.Process.WaitForExit(1500), "the child ended");
            }
        }
        finally { Directory.Delete(folder, recursive: true); }
    }

    internal static string[] IdsOf(string file)
    {
        using var child = new Child();
        return child.Ask("list", ("path", file)).GetProperty("plugins").EnumerateArray().Select(p => p.GetProperty("id").GetString()!).ToArray();
    }

    internal static string RequireSuite()
    {
        var relative = Path.Combine("src", "JuceSharp.Native", "build", "test-plugins", "DcTestSuite.vst3");
        for (var d = new DirectoryInfo(AppContext.BaseDirectory); d is not null; d = d.Parent)
            if (File.Exists(Path.Combine(d.FullName, relative))) return Path.Combine(d.FullName, relative);
        Assert.Skip("the test-only DcTestSuite.vst3 was not built (native target dc_test_suite)");
        return "";
    }

    private sealed class Child : IDisposable
    {
        private readonly NamedPipeServerStream _pipe;
        private readonly StreamReader _reader;
        private int _id;

        public Child()
        {
            var exe = Path.Combine(AppContext.BaseDirectory, "juce_vst_host.exe");
            if (!File.Exists(exe)) Assert.Skip($"no juce_vst_host.exe next to the test assembly ({exe})");
            var name = "dcvb_list_" + Guid.NewGuid().ToString("N");
            _pipe = new NamedPipeServerStream(name, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous);
            Process = Process.Start(new ProcessStartInfo(exe,
                $"shm={name}s req={name}q resp={name}r pipe={name} sr=48000 block=256 parent={Environment.ProcessId}")
            { UseShellExecute = false, CreateNoWindow = true })!;
            using var limit = new CancellationTokenSource(Deadlock);
            Wait(_pipe.WaitForConnectionAsync(limit.Token));
            _reader = new StreamReader(_pipe, new UTF8Encoding(false));
            // This pipe has no buffer, so the child waits until its first line is read.
            Read(line => line.GetProperty("op").GetString() == "hello");
        }

        public Process Process { get; }

        public void Send(string op, params (string Name, object Value)[] values)
        {
            var request = values.ToDictionary(v => v.Name, v => v.Value);
            request["op"] = op;
            request["id"] = ++_id;
            Wait(_pipe.WriteAsync(Encoding.UTF8.GetBytes(JsonSerializer.Serialize(request) + "\n")).AsTask());
        }

        public JsonElement Ask(string op, params (string Name, object Value)[] values)
        {
            Send(op, values);
            return Read(line => line.TryGetProperty("id", out var id) && id.GetInt32() == _id);
        }

        public JsonElement Next(string name) => Read(line => line.TryGetProperty("event", out var e) && e.GetString() == name);

        private JsonElement Read(Func<JsonElement, bool> wanted)
        {
            while (true)
            {
                var read = _reader.ReadLineAsync();
                Wait(read);
                Assert.NotNull(read.Result);
                var line = JsonDocument.Parse(read.Result).RootElement;
                if (wanted(line)) return line;
            }
        }

        private static void Wait(Task task) => Assert.True(task.Wait(Deadlock), "the child did not answer");

        public void Dispose()
        {
            try { Process.Kill(entireProcessTree: true); } catch (InvalidOperationException) { }
            _pipe.Dispose();
            Process.Dispose();
        }
    }
}
