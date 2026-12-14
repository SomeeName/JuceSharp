# Changelog

The version lives in `Directory.Build.props` at the repository root (one
`<Version>` for every packable project) and a second time in
`src/JuceSharp.Native/CMakeLists.txt`, which feeds `dca_version_string()`;
`PackagingLintTests` asserts the two agree. Every entry names the ABI version
it requires, because the managed wrapper demands exact equality and refuses a
stale `juce_sharp.dll`.

## 1.6.0 (2026-12-14)

**ABI v54.**

- **The time stretcher's own latency** — `dca_source_get_stretcher_latency_samples`
  (and `JuceAudioSource.StretcherLatencySamples`) report how long after the
  audible position the song really comes out of Rubber Band, in output samples.
  With a speed change or a pitch shift a playhead that subtracts it matches the
  heard sound; before, it ran ahead by about 60 ms of song at 0.5x and 100 ms
  at 1.5x (DotCharter #1239).
- **The chart voice follows the heard song** — the engine's song clock, which
  the chart voice plays along to, now takes the stretcher's latency off too.
  With a speed change or a pitch shift the chart voice sounded ahead of the song
  by that delay (DotCharter #1242). No ABI change.
- **An unplugged ASIO interface no longer hangs the reopen** — the engine closes
  an ASIO device whose callbacks stopped before JUCE's reset timer reloads a
  driver whose hardware is gone, and `dca_engine_reopen_device` waits at most
  10 s, refuses a second call while one is stuck, and logs every driver step
  (JUCE's ASIO log included) (DotCharter #1340). No ABI change.

## 1.5.0 (2026-12-03)

**ABI v53.**

- **Diatonic harmonizer pedal (`diatonicharm`)** — a new pitch-drawer module.
  Key and scale are set by hand and the added voice stays in them: "a 3rd up"
  is 3 or 4 semitones depending on the note. Intervals 3rd to octave, up or
  down, an optional second voice, major, natural minor, harmonic minor,
  pentatonic, blues and chromatic. The dry guitar is not delayed (the node
  reports zero latency); the added voice is about 18 ms late. No ABI change.
  `AutocorrTracker::prepare(rate, minHz)`, `HarmonizerCore::setShiftRatio` and
  `setSearchFloorMs` are new; the default behaviour of both is unchanged.

- **Separate levels for the metronome and the clap** —
  `dca_engine_set_click_gain` / `dca_engine_get_click_gain` and
  `JuceAudioEngine.SetClickGain(JuceClickGroup, float)` /
  `GetClickGain` set the level of the metronome ticks and of the clap on their
  own (1 = the built-in level, 0 = silent, at most 4). Lock-free, safe while
  audio runs. The level belongs to the engine: a host that creates a new engine
  sets it again.

- **Reopen the device in place after a replug** —
  `dca_engine_reopen_device` / `JuceAudioEngine.ReopenDevice()` closes the
  device, rescans the driver and opens the setup the app last asked for again on
  the same engine (not the default device the driver fell back to after the
  unplug), so sources, stems, plug-ins and seat settings stay loaded. A device
  that comes back at another rate is re-prepared like a reconfigure, and the
  streaming mirror is reopened. It fails cleanly (`NotOpened`, reason logged)
  when the device is not back yet, an offline render holds the device, or the
  engine is stopped, and returns `OtherDeviceOpened` (device closed again) when
  the driver opened a different device.

## 1.4.3 (2026-11-22)

**ABI v51** (unchanged).

- **Docs stored as UTF-8** — the changelog and a DSP test fixture held
  characters saved in a legacy Windows encoding; both are now plain UTF-8, and
  a new test checks that every doc decodes as strict UTF-8. No API or ABI
  change.

## 1.4.1 (2026-11-22)

**ABI v51** (unchanged).

- **Builds on CMake 4.5** — the NeuralAudio fetch now drops a stray argument
  from that library's `source_group()` calls, which CMake 4.5 rejects
  ("source_group given unknown argument"); CMake 4.4 and earlier build the
  same as before.

## 1.4.0 (2026-11-21)

**ABI v51.**

- **Sandboxed VST per seat (ABI v50)** — each player seat runs its sandboxed
  plug-in in its own child process, and all seats share one collection
  deadline, so one stalled plug-in no longer holds the others.
- **Seat routing for the chart sound (ABI v51)** — routing masks send the
  chart sound to any set of seats; each route plays at one shared level.
- **Chart gain above unity** boosts the seat's monitor mix after the rig.
- **Render-to-wav and transport fixes** — the resampling source is read only
  inside its length, failures are reported, a replaced clock source is drained,
  and a replaced voice finishes its cross-fade on an input-less device.

## 1.3.0 (2026-10-25)

**ABI v49.**

- **Device channel names** — `dca_engine_get_channel_names`
  (`JuceAudioEngine.GetChannelNames`, also on `IJuceAudioEngine`) returns the
  input or output channel names the OPEN device reports, entry i naming
  channel i. A device that is not the open one on that side gets no names.
- **A mono output hears both channels.** A device with one active output now
  runs a two-wide master bus and writes (L + R) / 2 to its channel,
  allocation-free; before, anything panned right never reached a mono out.

## 1.2.0 (2026-10-22)

**ABI v48.**

- **Static MSVC runtime** — `juce_sharp.dll` and `juce_vst_host.exe` link the
  C/C++ runtime statically (`JUCESHARP_STATIC_CRT`, default ON), so a release
  zip loads on a Windows without the VC++ 2015-2022 x64 redistributable. Both
  files import only Windows system DLLs.
- **Untrusted inputs bounded.** A NAM capture declaring an absurd sample rate
  dry-bypasses (status `rateMismatch`) instead of terminating the host; `.wem`
  input is capped at 256 MiB, read once, and a `.wem` song is never streamed
  (it is refused when it does not fit the preload budget); a plugin state over
  2 GiB is refused by `dca_plugin_save_state`; stem names from a model yaml must
  be `[A-Za-z0-9_-]+` and stay inside `--out`.
- **`dca_engine_chart_source_set_notes_for_player2`** — the chart note upload
  with the byte length of the notes buffer; `JuceAudioEngine.SetChartNotes`
  uses it.
- **Python sidecar supply chain pinned end to end** (`JuceSharp.StemSeparation`).
  pip is bootstrapped from a SHA-256-pinned wheel instead of `get-pip.py`
  (`GetPipUrl` / `GetPipSha256` are replaced by `PipWheelUrl` /
  `PipWheelSha256`, both required, https only). Packages install from a
  generated hash lock with `--require-hashes --no-deps --only-binary :all:`;
  `EnsurePackagesAsync` refuses specs outside `PythonPackagePins` and any
  non-Windows platform. Demucs weights are fetched by `StemSeparator` from a
  pinned HuggingFace revision with a full SHA-256 per file
  (`StemSeparationOptions.DemucsWeightsDirectory`); unpinned model names are
  refused and the script never lets demucs download. The interpreter is never
  taken from PATH, and the bootstrap gate is a lock file in the root instead of
  a machine-wide named semaphore. **Breaking:** no system-Python fallback on
  Linux/macOS.
- **Safe checkpoint loading** (`JuceSharp.StemSeparation`). torch is pinned to
  >= 2.6 and checkpoints load with `weights_only=True` first; the full pickle
  fallback (`CkptToOnnxConverter.AllowUnsafePickleFallback`) runs only when the
  caller opts in. `.safetensors` never unpickles.

## 1.1.0 (2026-10-20)

**ABI v47** (unchanged).

- **CI on GitHub Actions** — the build and test workflow runs on the public
  repository (SHA-pinned actions, read-only token, a virtual audio device for
  the device tests); the private-submodule token is optional.
- **Sponsor button** — `FUNDING.yml` (Ko-fi).

## 1.0.0 (2026-10-20): initial public release

**ABI v47.**

- **Native engine** — a JUCE 9 audio engine behind a versioned C ABI
  (`dotcharter_audio.h`): WASAPI / DirectSound / ASIO device I/O, device
  catalogue, host fallback and hot reconfiguration, xrun and health counters.
- **Playback** — file decoding and transport with Rubber Band time-stretch and
  pitch-shift, loop regions, a mixer, offline render to WAV.
- **Live input** — per-seat input routing and monitoring for several players,
  drop tune, EQ bank, meters, mirror output and an external-process insert.
- **Tone rig** — an in-house, reorderable, allocation-free DSP rig (drive, amp
  and cab, filter, modulation, pitch, delay, reverb, dynamics, utility) with
  edit scopes, sidechain and delay compensation; NAM model playback.
- **Plug-in hosting** — VST3 on the input bus and as a MIDI instrument,
  in-process or sandboxed in a child process.
- **MIDI** — input and output devices, MIDI instruments.
- **Analysis** — FFT, tuner, onset/pitch and beat detection, chromagram and
  chord detection, spectrogram and peaks (`JuceSharp.Dsp`).
- **Stem separation** — ONNX (HTDemucs, MDX-Net, BS-RoFormer; DirectML or CPU)
  and demucs.cpp backends with verified model downloads.
- **Safety nets** — a real-time safety gate for the audio callback and a
  managed test suite that runs without the native DLL.
