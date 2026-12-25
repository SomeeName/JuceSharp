using JuceSharp.Dsp;
using Xunit;

namespace JuceSharp.Tests;

/// <summary>
/// The pitch search, the constant-Q transform and the FFT work on several lags, bins or butterflies at
/// once. The results are pinned to the exact bits, so these tests compare them with the simple loops
/// and allow no tolerance.
/// </summary>
public sealed class SimdDetectionLoopTests
{
    private const int Sr = 48000;

    /// <summary>The open strings of basses and guitars from a low B to a high E, a little out of tune.</summary>
    public static TheoryData<double> Pitches { get; } = [.. Enumerable.Range(23, 42).Select(midi => midi + 0.13)];

    // ------------------------------------------------------------- pitch search

    [Theory]
    [MemberData(nameof(Pitches))]
    public void Tuner_ReadsTheSameBitsAsTheSimpleLoop(double midi)
    {
        var audio = Pluck(midi, 12000);
        foreach (var (window, minFreq) in new[] { (2048, 30f), (4096, 30f), (4096, 25f), (1024, 60f), (300, 450f) })
        {
            var tuner = new JuceChromaticTuner(Sr, window, minFreq);
            for (int at = 0; at + window <= audio.Length; at += 997)
                AssertSameReading(tuner, audio.AsSpan(at, window));
        }
    }

    [Fact]
    public void Tuner_ReadsTheSameBitsAsTheSimpleLoop_OnSoundsWithoutAPitch()
    {
        var random = new Random(2207);
        var noise = new float[4096];
        for (int i = 0; i < noise.Length; i++) noise[i] = (float)random.NextDouble() - 0.5f;
        float[] constant = [.. Enumerable.Repeat(0.3f, 4096)];
        float[] huge = [.. Pluck(40, 4096).Select(v => v * 1e17f)];
        float[] withNaN = [.. noise];
        withNaN[1234] = float.NaN;

        foreach (var audio in new[] { noise, constant, huge, withNaN, new float[4096] })
        {
            // One tuner for all of them: nothing of the last window may be left over.
            var tuner = new JuceChromaticTuner(Sr, 4096, 30f);
            AssertSameReading(tuner, Pluck(45, 4096));
            AssertSameReading(tuner, audio);
        }
    }

    [Fact]
    public void Tuner_StopsAfterTheFirstDip()
    {
        var tuner = new JuceChromaticTuner(Sr, 4096, 30f);
        Assert.NotNull(tuner.Detect(Pluck(64, 4096))); // E4 has a period of 146 samples
        Assert.InRange(tuner.LagsCalculated, 147, 192);
    }

    private static void AssertSameReading(JuceChromaticTuner tuner, ReadOnlySpan<float> audio)
    {
        var expected = SimpleYin(tuner, audio);
        var actual = tuner.Detect(audio);
        Assert.Equal(expected is null, actual is null);
        if (expected is not { } e || actual is not { } a) return;
        Assert.Equal(BitConverter.SingleToInt32Bits(e.Frequency), BitConverter.SingleToInt32Bits(a.FrequencyHz));
        Assert.Equal(BitConverter.SingleToInt32Bits(e.Confidence), BitConverter.SingleToInt32Bits(a.Confidence));
        Assert.Equal(e.Clamped, a.Clamped);
    }

    // The pitch search with a loop over all lags and one sample at a time.
    private static (float Frequency, float Confidence, bool Clamped)? SimpleYin(JuceChromaticTuner tuner, ReadOnlySpan<float> x)
    {
        int window = tuner.WindowSize;
        float energy = 0;
        for (int i = 0; i < window; i++) energy += x[i] * x[i];
        if (!float.IsFinite(energy) || energy / window < 1e-6f) return null;

        int minTau = Math.Max(2, (int)(tuner.SampleRate / tuner.MaxFrequency));
        int maxTau = Math.Min(window / 2, (int)(tuner.SampleRate / tuner.MinFrequency));
        if (maxTau <= minTau) return null;
        var diff = new float[maxTau + 1];
        diff[0] = 1f;
        float running = 0;
        for (int tau = 1; tau <= maxTau; tau++)
        {
            float sum = 0;
            for (int i = 0; i < window - tau; i++)
            {
                float delta = x[i] - x[i + tau];
                sum += delta * delta;
            }

            running += sum;
            diff[tau] = running == 0 ? 1f : sum * tau / running;
        }

        int chosen = minTau;
        while (chosen <= maxTau && !(diff[chosen] < tuner.Threshold)) chosen++;
        if (chosen > maxTau) return null;
        while (chosen + 1 <= maxTau && diff[chosen + 1] < diff[chosen]) chosen++;

        float t0 = diff[chosen - 1], t1 = diff[chosen], t2 = chosen + 1 <= maxTau ? diff[chosen + 1] : t1;
        float denom = t0 + t2 - 2 * t1;
        float frequency = tuner.SampleRate / (denom == 0 ? chosen : chosen + 0.5f * (t0 - t2) / denom);
        if (!float.IsFinite(frequency) || frequency < tuner.MinFrequency || frequency > tuner.MaxFrequency) return null;
        return (frequency, 1f - Math.Clamp(diff[chosen], 0f, 1f), chosen >= maxTau);
    }

    // ------------------------------------------------------------- constant-Q

    [Fact]
    public void ConstantQ_GivesTheSameBitsAsTheSimpleLoop_InBothModes()
    {
        const int gap = 40000;
        float[] audio = [.. Pluck(28, 20000), .. Pluck(45, 20000), .. Pluck(64, 20000)];
        var cqt = Live();
        cqt.Push(audio.AsSpan(0, gap), -5000);
        AssertStreamedFrames(cqt, audio, -5000);

        // A jump in the stream starts the transform again.
        cqt.Push(audio.AsSpan(gap), 1_000_000);
        AssertStreamedFrames(cqt, audio[gap..], 1_000_000);

        // Offline the window leaves the clip on both sides.
        cqt.AnalyzeWhole(audio);
        for (long frame = 0; frame <= cqt.NewestFrame; frame += 13)
            AssertFrame(cqt, frame, audio, frame * cqt.Hop);
    }

    [Fact]
    public void ConstantQ_KeepsABadSampleOutOfBinsThatDontReachIt()
    {
        var audio = Pluck(45, 20000);
        audio[9000] = float.NaN;
        audio[12000] = float.PositiveInfinity;
        var cqt = Live();
        cqt.AnalyzeWhole(audio);
        long frame = 8000 / cqt.Hop;
        AssertFrame(cqt, frame, audio, frame * cqt.Hop);
        Assert.Equal(0f, cqt.Magnitude(0, frame));                   // a long kernel reaches the NaN
        Assert.True(cqt.Magnitude(cqt.BinCount - 1, frame) > 0f);    // a short one doesn't
    }

    [Fact]
    public void ConstantQ_InstancesWithTheSameSettingsShareTheirKernels()
    {
        var first = Live();
        Assert.Same(first.Kernels, Live().Kernels);
        var otherRate = new JuceConstantQ(44100, maxKernelSamples: 2048);
        Assert.NotSame(first.Kernels, otherRate.Kernels);
        Assert.NotSame(otherRate.Kernels, new JuceConstantQ(44100, maxKernelSamples: 1024).Kernels);
    }

    private static JuceConstantQ Live() => new(Sr, fMinMidi: LiveCqtConfig.MinMidi, binCount: LiveCqtConfig.BinCount,
        maxKernelSamples: LiveCqtConfig.MaxKernelSamples, subOctaveBins: LiveCqtConfig.SubOctaveBins);

    private static void AssertStreamedFrames(JuceConstantQ cqt, float[] audio, long position)
    {
        Assert.True(cqt.NewestFrame - cqt.OldestFrame > 20);
        for (long frame = cqt.OldestFrame; frame <= cqt.NewestFrame; frame += 7)
            AssertFrame(cqt, frame, audio, frame * cqt.Hop - position);
    }

    private static void AssertFrame(JuceConstantQ cqt, long frame, float[] audio, long center)
    {
        for (int bin = cqt.LowestBin; bin < cqt.BinCount; bin++)
        {
            Assert.Equal(
                BitConverter.SingleToInt32Bits(SimpleMagnitude(cqt, bin, audio, center)),
                BitConverter.SingleToInt32Bits(cqt.Magnitude(bin, frame)));
        }
    }

    // One bin with its own kernel, one sample at a time.
    private static float SimpleMagnitude(JuceConstantQ cqt, int bin, float[] audio, long center)
    {
        double q = 1.0 / (Math.Pow(2.0, 1.0 / cqt.BinsPerOctave) - 1.0);
        double fb = cqt.FMinHz * Math.Pow(2.0, bin / (double)cqt.BinsPerOctave);
        int len = Math.Max(4, Math.Min((int)Math.Round(q * cqt.SampleRate / fb), cqt.MaxKernelSamples)) | 1;
        int half = (len - 1) / 2;
        double norm = 0;
        for (int n = 0; n < len; n++) norm += 0.5 - 0.5 * Math.Cos(2.0 * Math.PI * n / (len - 1));
        float re = 0, im = 0;
        for (int n = 0; n < len; n++)
        {
            long at = center - half + n;
            if (at < 0 || at >= audio.Length) continue;
            double w = 0.5 - 0.5 * Math.Cos(2.0 * Math.PI * n / (len - 1));
            double arg = 2.0 * Math.PI * fb * (n - half) / cqt.SampleRate;
            re += audio[at] * (float)(w * Math.Cos(arg) / norm);
            im += audio[at] * (float)(-w * Math.Sin(arg) / norm);
        }

        float magnitude = MathF.Sqrt(re * re + im * im);
        return float.IsFinite(magnitude) ? magnitude : 0f;
    }

    // ------------------------------------------------------------- FFT

    [Fact]
    public void Fft_GivesTheSameBitsAsTheSimpleLoop_ForEveryPowerOfTwo()
    {
        var random = new Random(2207);
        for (int size = 2; size <= 32768; size *= 2)
        {
            var re = new float[size];
            var im = new float[size];
            for (int i = 0; i < size; i++)
            {
                re[i] = (float)random.NextDouble() - 0.5f;
                im[i] = (float)random.NextDouble() - 0.5f;
            }

            float[] expectedRe = [.. re], expectedIm = [.. im];
            SimpleFft(expectedRe, expectedIm);
            new JuceFft(size).Forward(re, im);
            Assert.Equal(expectedRe.Select(BitConverter.SingleToInt32Bits), re.Select(BitConverter.SingleToInt32Bits));
            Assert.Equal(expectedIm.Select(BitConverter.SingleToInt32Bits), im.Select(BitConverter.SingleToInt32Bits));
        }
    }

    private static void SimpleFft(float[] re, float[] im)
    {
        int size = re.Length;
        for (int i = 0, j = 0; i < size; i++)
        {
            if (j > i)
            {
                (re[i], re[j]) = (re[j], re[i]);
                (im[i], im[j]) = (im[j], im[i]);
            }

            int bit = size >> 1;
            for (; (j & bit) != 0; bit >>= 1) j ^= bit;
            j |= bit;
        }

        for (int half = 1; half < size; half *= 2)
        {
            int step = size / (2 * half);
            for (int k = 0; k < size; k += 2 * half)
            {
                for (int j = 0; j < half; j++)
                {
                    double angle = -2.0 * Math.PI * (j * step) / size;
                    float c = (float)Math.Cos(angle), s = (float)Math.Sin(angle);
                    int a = k + j, b = a + half;
                    float tre = re[b] * c - im[b] * s;
                    float tim = re[b] * s + im[b] * c;
                    re[b] = re[a] - tre;
                    im[b] = im[a] - tim;
                    re[a] += tre;
                    im[a] += tim;
                }
            }
        }
    }

    // ------------------------------------------------------------- signals

    private static float[] Pluck(double midi, int samples)
    {
        var random = new Random(41);
        double hz = 440 * Math.Pow(2, (midi - 69) / 12);
        var audio = new float[samples];
        for (int i = 0; i < samples; i++)
        {
            double t = i / (double)Sr;
            double value = 0.002 * (random.NextDouble() - 0.5);
            for (int partial = 1; partial <= 6; partial++)
                value += Math.Sin(2 * Math.PI * hz * partial * t + partial) / partial * Math.Exp(-2 * t);
            audio[i] = (float)(0.3 * value);
        }

        return audio;
    }
}
