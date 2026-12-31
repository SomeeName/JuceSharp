using System.Runtime.InteropServices;

namespace JuceSharp.Interop;

// dca_chart_source_status — cbSize-style like DcaXrunStats; 112 bytes (v40
// appended the last six fields to the v38 80).
[StructLayout(LayoutKind.Sequential)]
internal struct DcaChartSourceStatus
{
    public int    StructBytes;
    public int    Enabled;
    public int    Voice;
    public int    Mode;
    public int    NoteCount;
    public int    ActiveVoices;
    public int    ClockBound;
    public int    ClockPlaying;
    public long   NotesStarted;
    public long   NotesChased;
    public long   NotesDropped;
    public double SongSeconds;
    public float  Gain;
    public float  Reserved0;
    public double OffsetSeconds;
    // ---- ABI v40 ----
    public int    Model;
    public int    Pickup;
    public uint   InstrumentFlags;
    public int    Sampled;
    public long   PackBytes;
    public int    VoiceLoaded;
    public int    Reserved1;
}
