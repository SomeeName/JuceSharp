using System;
using System.Collections.Generic;

namespace JuceSharp.Interop;

/// <summary>
/// Engine calls that act on several sources at once. Neither the engine nor a source can be freed while one runs.
/// Without sources they do nothing.
/// </summary>
internal static class SourceGroupCalls
{
    internal static void Seek(NativeHandleOwner? owner, IReadOnlyList<JuceAudioSource> sources, TimeSpan position, bool play) =>
        Run(owner, sources, (engine, handles) => JuceAudioEngine.Check(
            NativeMethods.EngineSeekSources(engine, handles, handles.Length, position.TotalSeconds, play ? 1 : 0),
            "engine_seek_sources"));

    internal static void Join(NativeHandleOwner? owner, JuceAudioSource song, IReadOnlyList<JuceAudioSource> stems, bool play, bool muteSong) =>
        Run(owner, stems, (engine, handles) => WithHandles([song], songHandle =>
        {
            JuceAudioEngine.Check(
                NativeMethods.EngineJoinStems(engine, songHandle[0], handles, handles.Length, play ? 1 : 0, muteSong ? 1 : 0),
                "engine_join_stems");
            // The engine already did it. This is what the getter answers.
            if (muteSong) song.Volume = 0f;
        }));

    internal static bool Buffer(NativeHandleOwner? owner, JuceAudioSource song, IReadOnlyList<JuceAudioSource> stems, TimeSpan timeout)
    {
        var ready = 1;
        Run(owner, stems, (engine, handles) => WithHandles([song], songHandle => JuceAudioEngine.Check(
            NativeMethods.EngineBufferStems(engine, songHandle[0], handles, handles.Length, (int)timeout.TotalMilliseconds, out ready),
            "engine_buffer_stems")));
        return ready != 0;
    }

    private static void Run(NativeHandleOwner? owner, IReadOnlyList<JuceAudioSource> sources, Action<nint, nint[]> call)
    {
        if (sources.Count == 0) return;
        if (owner == null) throw new ObjectDisposedException(nameof(JuceAudioEngine));
        var engine = owner.Acquire(nameof(JuceAudioEngine));
        try { WithHandles(sources, handles => call(engine, handles)); }
        finally { owner.Release(); }
    }

    private static void WithHandles(IReadOnlyList<JuceAudioSource> sources, Action<nint[]> call)
    {
        var handles = new nint[sources.Count];
        var pinned = 0;
        try
        {
            for (; pinned < handles.Length; pinned++) handles[pinned] = sources[pinned].AcquireForEngineCall();
            call(handles);
        }
        finally
        {
            while (pinned > 0) sources[--pinned].ReleaseForEngineCall();
        }
    }
}
