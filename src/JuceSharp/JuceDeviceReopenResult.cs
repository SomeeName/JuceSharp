namespace JuceSharp;

/// <summary>What <see cref="JuceAudioEngine.ReopenDevice" /> did (ABI v52).</summary>
public enum JuceDeviceReopenResult
{
    /// <summary>The device the app last asked for is open again.</summary>
    Reopened,

    /// <summary>
    /// Nothing is open: the device is not back yet, an offline render holds it,
    /// or the engine is not running. A later call tries the same setup again.
    /// </summary>
    NotOpened,

    /// <summary>
    /// The driver opened a different device than the one asked for. The engine
    /// closed it again; replace the engine instead of trying again.
    /// </summary>
    OtherDeviceOpened,
}
