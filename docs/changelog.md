# Changelog

The version lives in `Directory.Build.props` at the repository root (one
`<Version>` for every packable project) and a second time in
`src/JuceSharp.Native/CMakeLists.txt`, which feeds `dca_version_string()`;
`PackagingLintTests` asserts the two agree. Every entry names the ABI version
it requires, because the managed wrapper demands exact equality and refuses a
stale `juce_sharp.dll`.

## 1.8.0 (2026-12-31)

**ABI v59.**

- **A plugin of a VST3 file by its id** - `dca_plugin_load_vst3_by_id` (and
  `JuceAudioEngine.LoadPlugin(path, pluginId)`) loads a saved choice also after an update
  changed the order in the file. `juce_vst_host.exe` has a new command `list` for the plugins of
  a file, and `load` takes their id (DotCharter #2516).
- **The sandbox child reports every change of a latency** - in the replies to `prepare` and
  `setState`, and as the event `latencyChanged` (DotCharter #2517). Events no longer wait until
  the parent sends its next command, which also stopped the plugin windows meanwhile.
- **One rig fades into another without a gap, also with splits** -
  `dca_engine_dsp_set_lanes_for_player` and `dca_engine_dsp_set_node_lane` (and
  `JuceDspChain.SetLanes`, `SetNodeLane`) play two whole rigs side by side and fade between
  them (DotCharter #2676).
- **Stems join a playing song without a skip** - `dca_engine_join_stems` (and
  `JuceAudioEngine.JoinStems`) starts them at the position a slowed or pitch-shifted song
  has already been read to. The song isn't moved. It can be muted in the same step.
  `dca_engine_buffer_stems` (`BufferStems`) lets stems that are streamed from disk read
  enough first, so that they don't join with a gap (DotCharter #2657).
- **A level for the guitar after the rig** - `dca_engine_set_guitar_gain` (and
  `JuceAudioEngine.SetGuitarGain`) changes how loud the live guitar is without
  changing its distortion. A chart sound in the same rig keeps its own level.
  While it is on, the guitar's level works in front of the rig and does change the
  distortion (DotCharter #2488).
- **The stem group always uses the finer stretcher (R3)** - `SetStretchQuality` no longer
  changes it. The song can be in the group with its stems, so only one stretcher works;
  at 100 % the output stays the same to the bit. A source in the group no longer keeps a
  stretcher of its own. A speed change with several stems no longer allocates on the
  audio thread (DotCharter #2487).
- **After a pause of the audio, `gain` and `namamp` start at their set gains** -
  the first block used to start at the old one (DotCharter #2489).

## 1.7.0 (2026-12-26)

**ABI v55.**

- **A damaged NAM capture is noticed** - when a capture can't be loaded, `namamp`
  unloads the one before it and passes the sound through. The new read-only
  parameters `loading` and `loadFailed` say so. Switching between two working
  captures fades from one to the other without a gap or a click, and at rates
  other than the capture's own the first moments after a load no longer have a
  gap. A file with too few weights or with extreme nesting counts as damaged
  (DotCharter #2333).
- **A song and its stems seek in one step** - `dca_engine_seek_sources` (and
  `JuceAudioEngine.SeekTogether`) moves several sources, and starts them, between
  two audio blocks. With one call per source a block could run in the middle and
  leave the stems one block apart until the next seek. The audio callback never
  waits for it: a block that falls into the seek leaves these sources out and
  plays everything else (DotCharter #2198).
- **JUCE 9.0.7** (from 9.0.3) - JUCE now checks malformed WAV, AIFF, FLAC, Ogg
  Vorbis, XML and JSON input and bad data from VST3 plug-ins. It also fixes
  MIDI device disconnects on Windows, WASAPI devices that only have inputs, and
  the size of some plug-in windows when they are reopened on a scaled display.
  Well-formed audio files decode exactly as before.
- **NeuralAudio 0.2.0** (from 0.1.3) - NAM captures take a little over half the
  processing time and sound the same. NAM's "Linear" and "Sequential" captures
  load too.
- **Microsoft.Extensions.Logging.Abstractions 10.0.16** (from 10.0.12) in
  `JuceSharp` and `JuceSharp.StemSeparation`. The packages still target .NET 10,
  so .NET 10 and .NET 11 apps can both use them. The Avalonia example moves to
  Avalonia 12.2.2.
- **The sandbox host reports the instrument's latency again** - the reply of
  `juce_vst_host.exe` to `prepare` has the `latency` of the loaded instrument in
  samples, because many plug-ins report another number at another sample rate.
  The field is missing when no instrument is loaded (DotCharter #2057). No ABI
  change.
- **Songs and stems load faster and need less memory meanwhile** - a file is
  read, converted to the device rate and packed to 16 bits in pieces, on several
  threads at once. Six stems of 5 minutes load in about half the time on a
  device at another sample rate, and the peak memory drops from 2.0 GB to
  1.4 GB (96 kHz device) or 0.8 GB (48 kHz device). Every sample of an
  intact file is the same as before (DotCharter #2198).
- **One long WAV, FLAC or Ogg song is decoded by up to four readers at once**,
  which about halves its load time once more. The samples stay the same: each
  reader is compared with the one before it, which decodes the part again when
  they differ. All songs that load together use at most half of the CPUs
  (DotCharter #2198).
- **Loaded songs and stems need less memory** - a few seconds after loading they
  are packed without loss in the background, when that saves at least an eighth.
  Opening takes as long as before, and playing goes on with the same samples
  (DotCharter #2214).
- **Stem separation needs less memory at the end** - stems are converted back to
  the song's sample rate one after the other, and each is let go before the next
  (DotCharter #2214).
- **The tone rig needs less CPU, with the same output bit for bit** - `cab`,
  `amp`, `rsamp` and `acousticsim` compute left and right once while both
  channels are the same, the cab computes two samples at once, the master
  limiter skips its peak detection while the audio is too quiet to need it, and
  `droptune` searches four periods at once and none in silence (DotCharter #2212).
- **Device lists scan the hardware once instead of twice**, an ASIO scan no
  longer walks the whole registry, and a driver that was already found isn't
  logged again on each scan. The engine's device lists no longer come from the
  device manager, so a scan can't empty a list that an open is reading, and
  plug-in editors keep drawing meanwhile (DotCharter #2213).
- **A damaged FLAC or WEM song plays on after the damage** when it ended the
  read: the rest used to be silent, now the next piece of about 3 seconds seeks
  past it. An error the WEM decoder throws still makes the open fail
  (DotCharter #2198).
- **Pitch and spectrum in a fraction of the CPU time, with exactly the same
  results** (DotCharter #2207). `JuceChromaticTuner` compares 32 lags at once and
  stops at the first dip: 0.04 ms instead of about 0.8 ms for a 2048-sample window.
  `JuceConstantQ` applies the kernels of 16 bins at once: 13 ms instead of 100
  to 170 ms per second of audio with the live settings. `JuceFft` is about twice
  as fast at 2048 to 16384 points. Instances of `JuceConstantQ` with the same
  settings share their kernels, so only the first one takes about 25 ms to build.
  The last table stays in memory (9 MB). No ABI change.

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
