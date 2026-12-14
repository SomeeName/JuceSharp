using System.Reflection;
using JuceSharp.AudioIo;
using JuceSharp.Dsp;
using JuceSharp.Interop;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
///     SomeeName/DotCharter#1688: every native entry family runs the one
///     process-wide ABI check before its first P/Invoke, so a stale
///     <c>juce_sharp.dll</c> throws <see cref="JuceAbiMismatchException" />
///     instead of being misread. The fake version is an <c>AsyncLocal</c>, so it
///     reaches only this test's own flow and never a test running beside it.
/// </summary>
[Collection("NativeEngine")]
public sealed class NativeAbiCheckTests
{
    private const uint WrongVersion = NativeMethods.ExpectedAbiVersion + 1000;

    public static TheoryData<string> Families() =>
    [
        "engine",
        "wem-decoder-file",
        "wem-decoder-memory",
        "wem-encoder",
        "module-catalog",
        "module-catalog-find",
        "stem-separation",
        "audio-decoder-probe",
        "audio-decoder-decode",
        "rsamp-load",
        "rsamp-unload",
        "rsamp-row-count",
        "device-catalog",
        "midi-input-enumerate",
        "midi-output-enumerate",
    ];

    [Theory]
    [MemberData(nameof(Families))]
    public void EveryFamilyThrowsAbiMismatchBeforeItsFirstNativeCall(string family)
    {
        var file = Path.GetTempFileName();
        try
        {
            using (NativeAbi.OverrideVersionForTests(WrongVersion))
            {
                var ex = Assert.Throws<JuceAbiMismatchException>(() => Enter(family, file));
                Assert.Equal(NativeMethods.ExpectedAbiVersion, ex.ExpectedAbiVersion);
                Assert.Equal(WrongVersion, ex.NativeAbiVersion);
            }
        }
        finally { File.Delete(file); }
    }

    [Fact]
    public void TheOverrideEndsWithItsScope()
    {
        using (NativeAbi.OverrideVersionForTests(NativeMethods.ExpectedAbiVersion))
            NativeAbi.EnsureVerified();
        using (NativeAbi.OverrideVersionForTests(WrongVersion))
            Assert.Throws<JuceAbiMismatchException>(NativeAbi.EnsureVerified);
        using (NativeAbi.OverrideVersionForTests(NativeMethods.ExpectedAbiVersion))
            NativeAbi.EnsureVerified();
    }

    private static void Enter(string family, string file)
    {
        switch (family)
        {
            case "engine": new JuceAudioEngine().Dispose(); break;
            case "wem-decoder-file": JuceWemDecoder.OpenFile(file).Dispose(); break;
            case "wem-decoder-memory": JuceWemDecoder.OpenMemory(new byte[] { 1 }).Dispose(); break;
            case "wem-encoder": JuceWemEncoder.EncodeVorbis(new float[2]); break;
            case "module-catalog": _ = JuceDspModuleCatalog.Modules; break;
            case "module-catalog-find": JuceDspModuleCatalog.Find("eq"); break;
            case "stem-separation": JuceStemSeparation.Separate(file, Path.GetTempPath(), file, 0, null, default); break;
            case "audio-decoder-probe": JuceAudioDecoder.Probe(file); break;
            case "audio-decoder-decode": JuceAudioDecoder.Decode(file); break;
            case "rsamp-load": JuceRsAmpTable.TryLoad(new byte[] { 1 }); break;
            case "rsamp-unload": JuceRsAmpTable.Unload(); break;
            case "rsamp-row-count": _ = JuceRsAmpTable.LoadedRowCount; break;
            case "device-catalog": JuceDeviceCatalog.Enumerate(); break;
            case "midi-input-enumerate": JuceMidiInput.Enumerate(); break;
            case "midi-output-enumerate": JuceMidiOutput.Enumerate(); break;
            default: throw new ArgumentOutOfRangeException(nameof(family), family, null);
        }
    }
}

/// <summary>
///     SomeeName/DotCharter#1689: no public API takes or hands out a raw engine
///     handle. Every engine-scoped call from outside the wrapper goes through an
///     object that pins the handle through its <c>NativeHandleOwner</c>. The only
///     public <c>nint</c>s left are the ASIO panel's parent WINDOW handle and a
///     loaded plugin's own read-only handle; neither is an engine handle.
/// </summary>
public sealed class NoPublicRawEngineHandleTests
{
    private static readonly HashSet<string> Allowed = new(StringComparer.Ordinal)
    {
        "JuceSharp.JuceAudioEngine.TryShowAsioControlPanel(parentWindow)",
        "JuceSharp.JuceAudioEngine.ShowAsioControlPanelAsync(parentWindow)",
        "JuceSharp.IJuceAudioEngine.TryShowAsioControlPanel(parentWindow)",
        "JuceSharp.IJuceAudioEngine.ShowAsioControlPanelAsync(parentWindow)",
        // A loaded plugin's own handle, read-only, and no public member accepts it.
        "JuceSharp.JuceAudioPlugin.Handle",
        "JuceSharp.IJuceAudioPlugin.Handle",
    };

    [Fact]
    public void NoPublicMemberTakesOrReturnsARawHandle()
    {
        var offenders = new List<string>();
        foreach (var type in typeof(JuceAudioEngine).Assembly.GetExportedTypes())
        {
            // A delegate's compiler-made (object, nint method) constructor is not an API.
            if (typeof(Delegate).IsAssignableFrom(type)) continue;
            const BindingFlags flags = BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static
                                       | BindingFlags.DeclaredOnly;
            foreach (var member in type.GetMembers(flags))
            {
                switch (member)
                {
                    case PropertyInfo p when IsHandle(p.PropertyType):
                        offenders.Add($"{type.FullName}.{p.Name}");
                        break;
                    case FieldInfo f when IsHandle(f.FieldType):
                        offenders.Add($"{type.FullName}.{f.Name}");
                        break;
                    case MethodBase m when !m.IsSpecialName || m is ConstructorInfo:
                        if (m is MethodInfo mi && IsHandle(mi.ReturnType))
                            offenders.Add($"{type.FullName}.{m.Name} returns nint");
                        foreach (var param in m.GetParameters())
                        {
                            if (IsHandle(param.ParameterType))
                                offenders.Add($"{type.FullName}.{m.Name}({param.Name})");
                        }
                        break;
                }
            }
        }
        offenders.RemoveAll(Allowed.Contains);
        Assert.True(offenders.Count == 0, "Public raw handles: " + string.Join(", ", offenders));
    }

    [Fact]
    public void TheMeterFacadeAndTheEngineHandleAreInternal()
    {
        Assert.False(typeof(JuceDspMeters).IsPublic);
        var handle = typeof(JuceAudioEngine).GetProperty("NativeHandle",
            BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
        Assert.NotNull(handle);
        Assert.False(handle!.GetMethod!.IsPublic);
        Assert.Null(typeof(IJuceAudioEngine).GetProperty("NativeHandle"));
    }

    private static bool IsHandle(Type t)
    {
        var bare = t.IsByRef ? t.GetElementType()! : t;
        return bare == typeof(nint);
    }
}
