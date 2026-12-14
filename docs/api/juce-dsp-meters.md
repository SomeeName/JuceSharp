# JuceDspNodeMeter (per-node DSP meters)

`namespace JuceSharp.Dsp` (in the **core `JuceSharp`** package, not
`JuceSharp.Dsp`)

The per-node DSP meters (ABI v30) are read through
[`JuceDspChain`](juce-dsp-chain.md). Every call there takes the engine handle
through the engine's `NativeHandleOwner` for the length of the call, so a poll
racing an engine `Dispose()` is a `false` (or a caught
`ObjectDisposedException`), never a read through freed native memory.

The old raw-handle façade, `JuceDspMeters`, took a bare `nint` and could not
offer that. It is internal now, and so is `JuceAudioEngine.NativeHandle`: no
public member takes or hands out a raw engine handle.

## `JuceDspNodeMeter`

`readonly record struct JuceDspNodeMeter(float InputPeak, float InputRms, float OutputPeak, float OutputRms)`

**Linear sample amplitudes for one node** — not dB, and not the song or master
bus. Convert to dB yourself if you need it.

## Reading meters

| Member on `JuceDspChain` | Description |
|---|---|
| `bool MeteringEnabled { get; set; }` | Turn metering on or off for this seat. The getter answers `false` for a dead engine; the setter throws. |
| `bool TryReadMeter(int nodeId, out JuceDspNodeMeter meter)` | Poll one node of this seat. `false` when metering is off, the node is gone or the engine is gone. |
| `bool TryReadMeters(Span<JuceDspNodeMeter> destination, out int nodeCount)` | Poll the whole seat in one call, in chain order. |

## Example

```csharp
using JuceSharp.Dsp;

var chain = engine.GetDspChain(player: 0);
chain.MeteringEnabled = true;

// per node
if (chain.TryReadMeter(cabNodeId, out JuceDspNodeMeter m))
    Console.WriteLine($"in {m.InputPeak:F3} / {m.InputRms:F3}   " +
                      $"out {m.OutputPeak:F3} / {m.OutputRms:F3}");

// whole seat
var meters = new JuceDspNodeMeter[64];
if (chain.TryReadMeters(meters, out var count)) { /* meters[..count] */ }

chain.MeteringEnabled = false;   // stop paying for it
```

## Notes

* **Metering is off until you ask for it, and you own the enable's lifetime.**
  Turn it off when the meter UI is hidden; a rig with nothing watching should
  not pay for the measurement.
* It is **poll-only**. There is no callback, no event, no push. Drive it from
  a UI timer.
* `nodeId` is engine-global (`player * 1_000_000 + local`); `TryReadMeter`
  rejects a node of another seat with an `ArgumentException`.
