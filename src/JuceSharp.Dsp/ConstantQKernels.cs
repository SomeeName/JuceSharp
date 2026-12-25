using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Intrinsics;

namespace JuceSharp.Dsp;

/// <summary>
/// The kernels of a <see cref="JuceConstantQ"/> and the loop that applies them. It never
/// changes after construction, so all transforms with the same settings share one.
///
/// <para>Neighbouring bins are stored in groups of <see cref="GroupBins"/>, one after the other
/// for each sample, and centred on the same sample. Shorter kernels are padded with zeros. One
/// sample is multiplied with a whole group at once, and every bin still adds its samples one
/// after the other. That gives exactly the bits of a simple loop per bin, so don't use a fused
/// multiply-add here. The padding only adds zeros.</para>
/// </summary>
internal sealed class ConstantQKernels
{
    private const int GroupBins = 16;

    // Real parts of a group's bins, then their imaginary parts, for each sample.
    private const int Stride = 2 * GroupBins;

    /// <summary>Everything the kernels depend on.</summary>
    internal readonly record struct Settings(
        int SampleRate, float FMinHz, int BinsPerOctave, int TotalBins, int SubOctaveBins, int MaxLength);

    // The table of the last settings used. A Live Play run and its retries use the same ones,
    // and at 9 MB one table is enough to keep.
    private static ConstantQKernels? s_last;

    private readonly Settings  _settings;
    private readonly int[]     _halfLen;     // (L-1)/2 per bin
    private readonly float[][] _groups;      // [group][sample * Stride + lane]
    private readonly int[]     _groupHalf;

    /// <summary>The kernels for these settings. The last ones are kept.</summary>
    internal static ConstantQKernels For(Settings settings)
    {
        var last = Volatile.Read(ref s_last);
        if (last is not null && last._settings == settings) return last;
        var kernels = new ConstantQKernels(settings);
        Volatile.Write(ref s_last, kernels);
        return kernels;
    }

    private ConstantQKernels(Settings settings)
    {
        _settings = settings;
        _halfLen  = new int[settings.TotalBins];

        // Constant Q: Q = 1 / (2^(1/bpo) - 1); kernel length L_b = Q * sr / f_b.
        double q = 1.0 / (Math.Pow(2.0, 1.0 / settings.BinsPerOctave) - 1.0);
        for (int p = 0; p < _halfLen.Length; p++)
        {
            int len = (int)Math.Round(q * settings.SampleRate / Frequency(p));
            len = Math.Min(len, settings.MaxLength);
            if (len < 4) len = 4;
            if ((len & 1) == 0) len++;     // odd → integer center
            _halfLen[p] = (len - 1) / 2;
            MaxHalf = Math.Max(MaxHalf, _halfLen[p]);
        }

        _groups    = new float[(_halfLen.Length + GroupBins - 1) / GroupBins][];
        _groupHalf = new int[_groups.Length];
        for (int g = 0; g < _groups.Length; g++)
        {
            var bins = _halfLen.AsSpan(g * GroupBins, Math.Min(GroupBins, _halfLen.Length - g * GroupBins));
            foreach (int half in bins) _groupHalf[g] = Math.Max(_groupHalf[g], half);
            _groups[g] = new float[(2 * _groupHalf[g] + 1) * Stride];
            for (int lane = 0; lane < bins.Length; lane++) FillKernel(g, lane);
        }
    }

    /// <summary>Half the length of the longest kernel, without its centre.</summary>
    internal int MaxHalf { get; }

    /// <summary>
    /// The magnitude of every bin at the centre of <paramref name="window"/>, which is
    /// <c>2 * MaxHalf + 1</c> samples long.
    /// </summary>
    internal void Magnitudes(ReadOnlySpan<float> window, Span<float> magnitudes)
    {
        // A zero of the padding times NaN or infinity is NaN and would reach bins whose own
        // kernel doesn't cover that sample.
        if (!AllFinite(window))
        {
            for (int p = 0; p < _halfLen.Length; p++) magnitudes[p] = SingleMagnitude(window, p);
            return;
        }

        Span<float> sums = stackalloc float[Stride];
        for (int g = 0; g < _groups.Length; g++)
        {
            SumGroup(window.Slice(MaxHalf - _groupHalf[g], 2 * _groupHalf[g] + 1), _groups[g], sums);
            int first = g * GroupBins;
            int count = Math.Min(GroupBins, _halfLen.Length - first);
            for (int lane = 0; lane < count; lane++)
                magnitudes[first + lane] = Magnitude(sums[lane], sums[GroupBins + lane]);
        }
    }

    // p is the physical index, which starts SubOctaveBins below fMin.
    private double Frequency(int p) =>
        _settings.FMinHz * Math.Pow(2.0, (p - _settings.SubOctaveBins) / (double)_settings.BinsPerOctave);

    private void FillKernel(int group, int lane)
    {
        int p = group * GroupBins + lane;
        double fb = Frequency(p);
        int half = _halfLen[p];
        int len = 2 * half + 1;
        var hann = new double[len];
        double wsum = 0;
        for (int n = 0; n < len; n++)
        {
            hann[n] = 0.5 - 0.5 * Math.Cos(2.0 * Math.PI * n / (len - 1));
            wsum += hann[n];
        }

        double norm = wsum > 0 ? wsum : 1.0;
        var taps = _groups[group];
        int at = (_groupHalf[group] - half) * Stride + lane;
        for (int n = 0; n < len; n++, at += Stride)
        {
            double arg = 2.0 * Math.PI * fb * (n - half) / _settings.SampleRate;
            taps[at] = (float)(hann[n] * Math.Cos(arg) / norm);
            taps[at + GroupBins] = (float)(-hann[n] * Math.Sin(arg) / norm);
        }
    }

    // AggressiveOptimization: without it the first calls run unoptimized, and vector code is then
    // slower than a simple loop.
    [MethodImpl(MethodImplOptions.AggressiveOptimization)]
    private static void SumGroup(ReadOnlySpan<float> window, float[] taps, Span<float> sums)
    {
        // The loop below reads without range checks.
        if (taps.Length != window.Length * Stride) throw new ArgumentException("Window and kernel lengths differ.");
        ref float tap = ref MemoryMarshal.GetArrayDataReference(taps);
        var re0 = Vector256<float>.Zero;
        var re1 = Vector256<float>.Zero;
        var im0 = Vector256<float>.Zero;
        var im1 = Vector256<float>.Zero;
        for (int n = 0; n < window.Length; n++)
        {
            var x = Vector256.Create(window[n]);
            re0 += x * Vector256.LoadUnsafe(ref tap);
            re1 += x * Vector256.LoadUnsafe(ref tap, 8);
            im0 += x * Vector256.LoadUnsafe(ref tap, 16);
            im1 += x * Vector256.LoadUnsafe(ref tap, 24);
            tap = ref Unsafe.Add(ref tap, Stride);
        }

        re0.CopyTo(sums);
        re1.CopyTo(sums[8..]);
        im0.CopyTo(sums[16..]);
        im1.CopyTo(sums[24..]);
    }

    /// <summary>One bin over its own samples only.</summary>
    private float SingleMagnitude(ReadOnlySpan<float> window, int p)
    {
        int group = p / GroupBins;
        int half = _halfLen[p];
        var taps = _groups[group];
        int at = (_groupHalf[group] - half) * Stride + p % GroupBins;
        float sr = 0, si = 0;
        foreach (float x in window.Slice(MaxHalf - half, 2 * half + 1))
        {
            sr += x * taps[at];
            si += x * taps[at + GroupBins];
            at += Stride;
        }

        return Magnitude(sr, si);
    }

    private static bool AllFinite(ReadOnlySpan<float> window)
    {
        foreach (float x in window)
        {
            if (!float.IsFinite(x)) return false;
        }

        return true;
    }

    /// <summary>
    /// A result that isn't finite never leaves a kernel. <see cref="JuceConstantQ.Push"/> replaces
    /// bad samples, but a sum can still overflow, and the offline path reads the caller's samples
    /// as they are. This keeps the floors, the frame energies and the noise floor finite.
    /// </summary>
    private static float Magnitude(float re, float im)
    {
        float m = MathF.Sqrt(re * re + im * im);
        return float.IsFinite(m) ? m : 0f;
    }
}
