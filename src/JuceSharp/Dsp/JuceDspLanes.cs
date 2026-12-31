namespace JuceSharp.Dsp;

/// <summary>Which of two rigs is heard while one fades into the other. See <see cref="JuceDspChain.SetLanes" />.</summary>
public enum JuceDspLanes
{
    /// <summary>One rig, as always.</summary>
    Closed = 0,

    /// <summary>Both lanes play, lane 0 is heard.</summary>
    Old = 1,

    /// <summary>Both lanes play, lane 1 is heard. The change to it is a fade of 10 ms.</summary>
    New = 2
}
