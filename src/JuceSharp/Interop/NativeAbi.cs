namespace JuceSharp.Interop;

/// <summary>
///     The one process-wide ABI check. Every native entry family (the engine, the
///     WEM codec, the DSP module catalogue, stem separation, the audio decoder,
///     the rsamp table and the device catalogue) calls
///     <see cref="EnsureVerified" /> before its first P/Invoke, so a stale
///     <c>juce_sharp.dll</c> throws <see cref="JuceAbiMismatchException" />
///     instead of being misread through structs and buffers of the wrong shape.
///     <para>
///         The first matching answer is remembered, so after that the check is one
///         volatile read. A mismatch is NOT remembered: every later call asks again
///         and throws again, which is the right answer for a DLL that cannot change
///         while the process runs.
///     </para>
/// </summary>
internal static class NativeAbi
{
    private static readonly AsyncLocal<uint?> VersionOverride = new();
    private static int _verified;

    /// <summary>Throws <see cref="JuceAbiMismatchException" /> when the loaded DLL
    /// reports a different <c>DCA_ABI_VERSION</c> than this wrapper was built
    /// against. Cheap after the first success.</summary>
    internal static void EnsureVerified()
    {
        if (VersionOverride.Value is { } fake)
        {
            Verify(fake);
            return;
        }
        if (Volatile.Read(ref _verified) != 0) return;
        Verify(NativeMethods.AbiVersion());
        Volatile.Write(ref _verified, 1);
    }

    /// <summary>
    ///     Test seam: until the returned scope is disposed, <see cref="EnsureVerified" />
    ///     on THIS async flow sees <paramref name="version" /> instead of asking the
    ///     DLL. It is an <see cref="AsyncLocal{T}" />, so tests running in parallel
    ///     on other flows still see the real DLL.
    /// </summary>
    internal static IDisposable OverrideVersionForTests(uint version)
    {
        var previous = VersionOverride.Value;
        VersionOverride.Value = version;
        return new Restore(previous);
    }

    private static void Verify(uint actual)
    {
        if (actual != NativeMethods.ExpectedAbiVersion)
            throw new JuceAbiMismatchException(NativeMethods.ExpectedAbiVersion, actual);
    }

    private sealed class Restore(uint? previous) : IDisposable
    {
        public void Dispose() => VersionOverride.Value = previous;
    }
}
