#include "RubberBandAudioSource.h"

#include "RtDiag.h"
#include "rubberband/RubberBandStretcher.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

namespace dotcharter {

using RubberBand::RubberBandStretcher;

// The slowest tempo a host is expected to set (DotCharter's speed floor,
// 0.25x), as a Rubber Band time ratio, and the fastest (2x). Slower or faster
// still plays, but its first use may grow a buffer on the audio thread. See
// presizeForRatioRangeLocked.
constexpr double kSlowestPreparedTimeRatio = 4.0;
constexpr double kFastestPreparedTimeRatio = 0.5;
// The pitch range the stretcher is prepared for, +-24 semitones (the host's
// own clamp). applyRatiosLocked keeps the pitch inside it, so no pitch the
// callback applies can need a bigger resampler buffer than prepare made.
constexpr double kHighestPreparedPitchScale = 4.0;
constexpr double kLowestPreparedPitchScale  = 0.25;

// The quality knob the host flips when stems are loaded: with 4+ R3 (Finer)
// stretchers running in parallel a busy CPU starts to glitch noticeably, and
// switching every stretcher to R2 (Faster) keeps the audio thread inside its
// budget at the cost of a small fidelity hit. 0 = Finer (default), 1 = Faster.
//
// It lives on the ENGINE (AudioEngine::stretchQualityFlag), not in a process
// global. dca_engine_set_stretch_quality takes a handle and used to ignore it,
// so one engine loading stems re-voiced every other engine in the process.

RubberBandAudioSource::RubberBandAudioSource(juce::PositionableAudioSource* inner,
                                             bool                           deleteInnerWhenRemoved,
                                             int                            numChannels,
                                             const std::atomic<int>*        engineQuality)
    : engineQuality_(engineQuality)
    , inner_(inner)
    , deleteInner_(deleteInnerWhenRemoved)
    , numChannels_(juce::jmax(1, numChannels))
{
}

RubberBandAudioSource::~RubberBandAudioSource()
{
    releaseResources();
    if (deleteInner_ && inner_ != nullptr) delete inner_;
    inner_ = nullptr;
}

void RubberBandAudioSource::prepareToPlay(int blockSize, double sampleRate)
{
    deviceSampleRate_ = sampleRate;
    deviceBlock_      = blockSize;

    if (inner_ != nullptr)
        inner_->prepareToPlay(blockSize, sampleRate);

    // In a stem group: the shared stretcher does the work, so this one would only
    // take memory and tens of ms to build. Leaving the group prepares again.
    if (bypass_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> lk(stretcherMutex_);
        releaseStretcherLocked();
        return;
    }

    // The OWNING engine's flag, not a process-global one.
    const bool useFaster = engineQuality_ != nullptr
                        && engineQuality_->load(std::memory_order_acquire) != 0;
    auto options = RubberBandStretcher::OptionProcessRealTime
                 | (useFaster ? RubberBandStretcher::OptionEngineFaster
                              : RubberBandStretcher::OptionEngineFiner)
                 | RubberBandStretcher::OptionPitchHighQuality
                 | RubberBandStretcher::OptionFormantPreserved;

    // Built and pre-sized BEFORE the lock: both take tens of ms, and the
    // callback takes stretcherMutex_ every block. Only the swap is locked.
    auto fresh = std::make_unique<RubberBandStretcher>(
        static_cast<size_t>(juce::jmax(1, (int) std::lround(sampleRate))),
        static_cast<size_t>(numChannels_),
        options,
        1.0, // initial time ratio; set in applyRatiosLocked
        1.0);
    fresh->setMaxProcessSize(static_cast<size_t>(juce::jmax(blockSize, 1024)));
    const int chunk = juce::jmin(juce::jmax(blockSize, 1), 1024);
    presizeForRatioRange(*fresh, numChannels_, chunk);

    // Pre-sizing has a cost: Rubber Band's resampler does not rewind its
    // buffer on reset(), so after it has once followed a ratio change, every
    // restart (this one, and the one after every seek) begins with the old
    // fill of that buffer still in it - silence coming out ahead of the song,
    // which the start-delay drop does not know about. Before #1241 that
    // happened after the first pitch change in a song; now it happens from the
    // start, with the buffer at its largest (up to ~130 samples). Measure it
    // once here against a stretcher that never changed ratio (whose restarts
    // are clean), once per resampling side (below 1.0 Rubber Band resamples
    // the input, above 1.0 the output), and drop it with the start delay.
    // The probe is the dearest part of a prepare (a second stretcher and four
    // renders), and it measures a property of Rubber Band, not of the song: the
    // same sample rate, channel count, engine and block sizes always pre-size
    // to the same buffers and give the same answer. So it runs once per such
    // set in the process and the answer is reused; a stem-group toggle
    // re-prepares several sources at once, and must stay quick.
    const int maxProcess = juce::jmax(blockSize, 1024);
    const StaleKey key { (int) std::lround(sampleRate), numChannels_, useFaster, chunk, maxProcess };
    double staleBelow = 0.0, staleAbove = 0.0;
    if (! lookupStale(key, staleBelow, staleAbove))
    {
        RubberBandStretcher reference(static_cast<size_t>(juce::jmax(1, (int) std::lround(sampleRate))),
                                      static_cast<size_t>(numChannels_), options, 1.0, 1.0);
        reference.setMaxProcessSize(static_cast<size_t>(maxProcess));
        constexpr double kBelow = 0.5, kAbove = 2.0;
        const int lagBelow = probeLag(renderProbe(*fresh, numChannels_, chunk, kBelow),
                                      renderProbe(reference, numChannels_, chunk, kBelow));
        const int lagAbove = probeLag(renderProbe(*fresh, numChannels_, chunk, kAbove),
                                      renderProbe(reference, numChannels_, chunk, kAbove));
        // In the resampler's own input samples: below 1.0 that is the song
        // (lag measured at speed 1), above 1.0 the stretched audio at the
        // pitch scale (lag measured in output samples, so times kAbove).
        staleBelow = juce::jmax(0, lagBelow);
        staleAbove = juce::jmax(0, lagAbove) * kAbove;

        storeStale(key, staleBelow, staleAbove);
    }
    fresh->reset();
    fresh->setTimeRatio(1.0);
    fresh->setPitchScale(1.0);

    std::unique_ptr<RubberBandStretcher> old;
    {
        std::lock_guard<std::mutex> lk(stretcherMutex_);
        publishReadAhead(0);
        stretching_       = false;
        discardRemaining_ = 0;
        preparedFaster_   = useFaster;
        staleResamplerBelow_ = staleBelow;
        staleResamplerAbove_ = staleAbove;
        old               = std::move(stretcher_);
        stretcher_        = std::move(fresh);
        ++builds_;
        // presizeForRatioRange left it at 1.0 / 1.0, whatever was applied before.
        appliedTempo_     = 1.0;
        clearQueueLocked();

        const int big = juce::jmax(blockSize * 8, 8192);
        pullBuffer_    .setSize(numChannels_, big, false, true, true);
        retrieveBuffer_.setSize(numChannels_, big, false, true, true);
        pullPtrs_    .assign(numChannels_, nullptr);
        pushPtrs_    .assign(numChannels_, nullptr);
        retrievePtrs_.assign(numChannels_, nullptr);

        dirty_.store(true, std::memory_order_release);
        applyRatiosLocked();
    }
    // `old` (a previous prepare's stretcher) is freed here, outside the lock.
}

namespace {
// Control thread only (prepareToPlay); never touched by the audio thread.
std::mutex& staleCacheMutex()
{
    static std::mutex m;
    return m;
}
using StaleValues = std::pair<double, double>;
std::map<std::tuple<int, int, bool, int, int>, StaleValues>& staleCache()
{
    static std::map<std::tuple<int, int, bool, int, int>, StaleValues> cache;
    return cache;
}
} // namespace

bool RubberBandAudioSource::lookupStale(const StaleKey& k, double& below, double& above)
{
    std::lock_guard<std::mutex> lk(staleCacheMutex());
    const auto it = staleCache().find({ k.sampleRate, k.channels, k.faster, k.chunk, k.maxProcess });
    if (it == staleCache().end()) return false;
    below = it->second.first;
    above = it->second.second;
    return true;
}

void RubberBandAudioSource::storeStale(const StaleKey& k, double below, double above)
{
    std::lock_guard<std::mutex> lk(staleCacheMutex());
    staleCache()[{ k.sampleRate, k.channels, k.faster, k.chunk, k.maxProcess }] = { below, above };
}

void RubberBandAudioSource::presizeForRatioRange(RubberBandStretcher& s, int numChannels, int chunk)
{
    // New ratios reach Rubber Band on the AUDIO thread (applyRatiosLocked), and
    // some of its buffers grow the first time a ratio needs more room than any
    // ratio before it:
    //   * R2 (Faster) grows its output ring for a slower time ratio: 2 x 320 KB
    //     the first time a song went to 80 % (JuceSharp #32);
    //   * both engines' resampler (BQResampler) grows its filter buffer for a
    //     new pitch ratio, inside process(): the first pitch change in a song
    //     allocated on the callback (DotCharter #1241).
    // None of them ever shrinks, and reset() keeps them. So drive the stretcher
    // through the extremes a host sets, here on the control thread, with a few
    // blocks of silence each so process() meets every ratio, then reset it:
    // every ratio inside that range later fits what is already there.
    // The resampler keeps two buffers and swaps them on a change of ratio, but
    // a change across pitch 1.0 (Rubber Band then resamples on the other side
    // of the stretch) RESETS it instead, and a reset rebuilds the live buffer
    // from the idle one - from nothing if it never swapped. So each side gets
    // a change within it (4 -> 2 -> 4, 1/4 -> 1/2 -> 1/4), which grows both.
    //
    // The range: the speed floor DotCharter sets (0.25x, kSlowestPreparedTimeRatio)
    // up to 2x, and the pitch range the host clamps to (+-24 semitones).
    struct Ratios { double time, pitch; };
    constexpr double hi = kHighestPreparedPitchScale, lo = kLowestPreparedPitchScale;
    static constexpr Ratios kExtremes[] = {
        { kSlowestPreparedTimeRatio, hi }, { kSlowestPreparedTimeRatio, hi / 2 }, { kSlowestPreparedTimeRatio, hi },
        { kSlowestPreparedTimeRatio, lo }, { kSlowestPreparedTimeRatio, lo * 2 }, { kSlowestPreparedTimeRatio, lo },
        { kFastestPreparedTimeRatio, hi }, { kFastestPreparedTimeRatio, hi / 2 }, { kFastestPreparedTimeRatio, hi },
        { kFastestPreparedTimeRatio, lo }, { kFastestPreparedTimeRatio, lo * 2 }, { kFastestPreparedTimeRatio, lo },
        { 1.0, 1.0 },
    };

    if (chunk <= 0 || numChannels <= 0) return;
    constexpr int kOutChunk = 8192;
    juce::AudioBuffer<float> silence(numChannels, chunk), sink(numChannels, kOutChunk);
    silence.clear();
    std::vector<const float*> in((size_t) numChannels);
    std::vector<float*>       out((size_t) numChannels);
    for (int c = 0; c < numChannels; ++c)
    {
        in [(size_t) c] = silence.getReadPointer(c);
        out[(size_t) c] = sink.getWritePointer(c);
    }

    // R2 builds its windows for the time ratio in hand and keeps the biggest
    // it has built, and a FAST ratio builds bigger ones: pre-sizing R2 at 2x
    // doubled its latency for the rest of the song (and put the playhead ~4 ms
    // further off after a pitch crossing). R2 only needs the slow end (its
    // output ring); its fast speeds did not allocate before #1241 either, which
    // RtSpeedChangeMidPlayIsAllocationFreeFaster keeps proving. R3 gets the
    // whole range.
    const bool faster = s.getEngineVersion() == 2;
    for (const auto& r : kExtremes)
    {
        if (faster && r.time == kFastestPreparedTimeRatio) continue;
        s.setTimeRatio(r.time);
        s.setPitchScale(r.pitch);
        // Until the new ratio has produced output (above 1.0 the resampler runs
        // on the output side, so only then has it met the ratio), and one more
        // block. What comes out is silence and is thrown away. A few blocks per
        // step: this runs on every prepare, so it must stay cheap.
        int got = 0, extra = 0;
        for (int fed = 0; extra < 2 && fed < 65536; fed += chunk)
        {
            s.process(in.data(), static_cast<size_t>(chunk), false);
            for (int avail = s.available(); avail > 0; avail = s.available())
                got += (int) s.retrieve(out.data(), static_cast<size_t>(juce::jmin(avail, kOutChunk)));
            if (got > 0) ++extra;
        }
    }
    s.reset();
}

std::vector<float> RubberBandAudioSource::renderProbe(RubberBandStretcher& s, int numChannels, int chunk, double pitch)
{
    // Silence with a burst of fixed pseudo-random noise, through `s` at pitch
    // `pitch` and speed 1, started the way beginStretchLocked starts (padded,
    // the start delay dropped). Channel 0 of what comes out. Control thread.
    constexpr int kBurstAt = 2048, kBurst = 1024, kLength = 8192;
    s.reset();
    s.setTimeRatio(1.0);
    s.setPitchScale(pitch);
    const int pad = (int) s.getPreferredStartPad();
    int       drop = (int) s.getStartDelay();

    juce::AudioBuffer<float> inBuf(numChannels, chunk), sink(numChannels, 8192);
    std::vector<const float*> in((size_t) numChannels);
    std::vector<float*>       out((size_t) numChannels);
    for (int c = 0; c < numChannels; ++c)
    {
        in [(size_t) c] = inBuf.getReadPointer(c);
        out[(size_t) c] = sink.getWritePointer(c);
    }

    std::vector<float> result;
    uint32_t seed = 12345u;
    auto drain = [&] {
        for (int avail = s.available(); avail > 0; avail = s.available())
        {
            const int n = (int) s.retrieve(out.data(), static_cast<size_t>(juce::jmin(avail, 8192)));
            const int skip = juce::jmin(drop, n);
            drop -= skip;
            result.insert(result.end(), sink.getReadPointer(0) + skip, sink.getReadPointer(0) + n);
        }
    };
    for (int at = -pad; at < kLength; at += chunk)
    {
        const int n = chunk;
        for (int i = 0; i < n; ++i)
        {
            const int pos = at + i;
            float v = 0.0f;
            if (pos >= kBurstAt && pos < kBurstAt + kBurst)
            {
                seed = seed * 1664525u + 1013904223u;
                v = 0.25f * ((float) (seed >> 8) / 8388608.0f - 1.0f);
            }
            for (int c = 0; c < numChannels; ++c) inBuf.setSample(c, i, v);
        }
        s.process(in.data(), static_cast<size_t>(n), false);
        drain();
    }
    s.reset();
    return result;
}

int RubberBandAudioSource::probeLag(const std::vector<float>& late, const std::vector<float>& reference)
{
    // The shift of `late` against `reference` (positive = later) that lines
    // the two up best: a plain cross-correlation over the burst.
    int    best = 0;
    double bestScore = -1.0;
    for (int lag = -64; lag <= 512; ++lag)
    {
        double score = 0.0;
        for (int i = 1024; i < 5120; ++i)
        {
            const int j = i + lag;
            if (j < 0 || j >= (int) late.size() || i >= (int) reference.size()) continue;
            score += (double) late[(size_t) j] * reference[(size_t) i];
        }
        if (score > bestScore) { bestScore = score; best = lag; }
    }
    return best;
}

void RubberBandAudioSource::releaseResources()
{
    if (inner_ != nullptr) inner_->releaseResources();
    // Destroying the stretcher must not race the audio thread using it, nor
    // the position poll: this runs on the device thread at every device
    // change, which is exactly when the other two are busiest.
    std::lock_guard<std::mutex> lk(stretcherMutex_);
    releaseStretcherLocked();
}

void RubberBandAudioSource::releaseStretcherLocked()
{
    publishReadAhead(0);
    stretcher_.reset();
    stretching_       = false;
    discardRemaining_ = 0;
    clearQueueLocked();
    pullBuffer_.setSize(0, 0);
    retrieveBuffer_.setSize(0, 0);
}

void RubberBandAudioSource::applyRatiosLocked()
{
    if (! stretcher_) return;
    // Acquire matches the release stores in setBaseRatio/setTempoFactor/
    // setPitchSemitones, so concurrent setters from different threads (UI
    // tempo slider + MIDI pitch event) all become visible together once
    // the audio thread observes dirty_=true.
    const double base  = baseRatio_  .load(std::memory_order_acquire);
    const float  tempo = tempoFactor_.load(std::memory_order_acquire);
    const float  pitch = pitchScale_ .load(std::memory_order_acquire);

    // Effective rubberband time ratio: base (file/dev SR) divided by tempo factor.
    // tempo > 1.0 means play faster -> shorter output -> smaller time ratio.
    const double timeRatio = base / juce::jmax(0.01f, tempo);
    const double newPitch = juce::jlimit(kLowestPreparedPitchScale, kHighestPreparedPitchScale, (double) pitch);
    const double oldPitch = stretcher_->getPitchScale();
    stretcher_->setTimeRatio(timeRatio);
    stretcher_->setPitchScale(newPitch);
    // R2 (Faster) moves its resampler to the other side of the stretch when
    // the pitch leaves 1.0 or crosses it, and RESETS it to do so. A reset
    // resampler restarts from its pre-sized idle buffer (see prepareToPlay):
    // stale fill comes out ahead of the song, and when it crosses, the song
    // the live buffer still held is thrown away. Either moves the sound
    // against the latency queue, which counts every output sample as song.
    // R3 (Finer) does not reset its resampler on a pitch change.
    if (preparedFaster_ && stretching_ && newPitch != oldPitch && newPitch != 1.0)
    {
        // Measured (RtPitchCrossingUnity*Faster): leaving 1.0 behaves like a
        // restart, the stale fill of the new side comes out late. Crossing 1.0
        // throws away what the old side's buffer held, its stale fill included
        // (which the start already dropped), and starts the new side short by
        // its own: the sound comes out EARLY by both. Before this the playhead
        // sat ~8 ms of song behind the sound after a crossing, against ~4 ms
        // before #1241 pre-sized the buffers.
        double shift = 0.0; // output samples the sound moved late (+) or early (-)
        if (oldPitch == 1.0)
            shift = staleResamplerOutputLocked();
        else if ((oldPitch < 1.0) != (newPitch < 1.0))
            shift = -(staleResamplerOutputAt(oldPitch, timeRatio) + staleResamplerOutputLocked());
        const int n = (int) std::lround(shift);
        // Late: drop that much output, unqueued, as a restart drops its start
        // delay; the sound keeps its place and the count stays right. Early:
        // the song it skipped never comes out, so take it off the queue.
        if (n > 0)      discardRemaining_ += n;
        else if (n < 0) queueConsumeOutputLocked((double) -n);
    }
    // Input samples per output sample from here on (the latency queue's unit).
    const double newTempo = 1.0 / timeRatio;
    if (newTempo != appliedTempo_)
    {
        appliedTempo_ = newTempo;
        // The input Rubber Band has not analysed yet (its look-ahead, half a
        // window: the preferred start pad) comes out at the NEW ratio; what it
        // has analysed already keeps the old one. Without this the queue counted
        // the whole look-ahead at the old tempo, and since the count is
        // cumulative the playhead stayed ~40 ms of song off after every change.
        retagNewestLocked((double) stretcher_->getPreferredStartPad(), newTempo);
    }
}

void RubberBandAudioSource::retagNewestLocked(double input, double tempo) noexcept
{
    // Walk back from the newest entry, splitting the one the boundary falls in.
    // A split needs one free slot; with none, the boundary entry is retagged
    // whole (the ring is far from full in practice — see kQueueCapacity).
    for (int k = queueCount_ - 1; k >= 0 && input > 0.0; --k)
    {
        auto& e = queue_[(queueHead_ + k) % kQueueCapacity];
        if (e.input <= input || queueCount_ == kQueueCapacity)
        {
            input  -= e.input;
            e.tempo = tempo;
            continue;
        }
        // Split: [0, k) untouched, entry k keeps its older part, a new entry
        // holding `input` at the new tempo goes after it; shift the rest up.
        for (int j = queueCount_; j > k + 1; --j)
            queue_[(queueHead_ + j) % kQueueCapacity] = queue_[(queueHead_ + j - 1) % kQueueCapacity];
        e.input -= input;
        queue_[(queueHead_ + k + 1) % kQueueCapacity] = { input, tempo };
        ++queueCount_;
        return;
    }
}

void RubberBandAudioSource::setBaseRatio(double r) noexcept
{
    baseRatio_.store(r > 0.0 ? r : 1.0, std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
}

void RubberBandAudioSource::setTempoFactor(float f) noexcept
{
    tempoFactor_.store(f > 0.0f ? f : 1.0f, std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
}

void RubberBandAudioSource::setPitchSemitones(float st) noexcept
{
    pitchScale_.store(std::pow(2.0f, st / 12.0f), std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
}

void RubberBandAudioSource::getNextAudioBlock(const juce::AudioSourceChannelInfo& info)
{
    // BEFORE the lock below, which the seek that moves this source holds. Nothing
    // is read, so the position stands still.
    if (seekGate_ != nullptr && seekGate_->leavesOut(seekTicket_))
    {
        if (info.buffer != nullptr) info.clearActiveBufferRegion();
        return;
    }

    // AUDIO THREAD, once per source per block — including the bypass and
    // unity fast paths below, which is why the RT gate measures this one.
    DCA_RT_LOCK_GUARD(stretcherMutex_, "stretcherMutex");

    // Bypassed: an upstream stem-group stretcher handles tempo/pitch for the
    // whole group, so pass straight through. There may be no stretcher at all.
    const bool bypassed = bypass_.load(std::memory_order_acquire);
    if (inner_ == nullptr || info.numSamples <= 0 || (! bypassed && ! stretcher_))
    {
        publishReadAhead(0);
        if (info.buffer != nullptr) info.clearActiveBufferRegion();
        return;
    }
    if (bypassed)
    {
        publishReadAhead(0);
        inner_->getNextAudioBlock(info);
        return;
    }

    // Fast path: no SR conversion, no tempo change and no pitch shift skips
    // Rubber Band completely — no process latency, no extra buffering, none of
    // the R3 engine's CPU. ONLY from a clean stretcher, though (JuceSharp #32):
    // once it has run, the inner has been read past what the listener has
    // heard, and that read-ahead is the song's next audio. Leaving for the fast
    // path then SKIPPED it (slowed -> 100 % jumped forward), and coming back
    // later replayed whatever the stretcher still held from then (100 % ->
    // slowed played stale audio). So a stretcher that has run keeps running —
    // at ratio 1.0, which Rubber Band treats as a near-transparent pass —
    // until the next seek resets it (repositionInner), where a jump is what
    // the listener asked for and the fast path resumes cleanly.
    // The alternatives, and why not: rewinding the inner by the read-ahead is
    // a seek on the AUDIO thread (AudioTransportSource::setNextReadPosition
    // takes ResamplingAudioSource's lock and, when streaming,
    // BufferingAudioSource's); draining the stretcher with a final process()
    // flushes its zero padding after the real audio, a dropout.
    if (atUnity() && ! stretching_)
    {
        // Nothing is being fed to the stretcher on this path, so there is no
        // read-ahead to compensate for.
        publishReadAhead(0);
        inner_->getNextAudioBlock(info);
        return;
    }

    if (dirty_.exchange(false, std::memory_order_acq_rel))
        applyRatiosLocked();

    if (! stretching_)
        beginStretchLocked();

    renderStretchedLocked(info);

    // Publish for the position poll, which must never touch stretcher_ itself.
    const int avail = stretcher_->available();
    publishReadAhead(avail > 0 ? avail : 0, stretcherLatencyLocked(avail > 0 ? avail : 0));
}

bool RubberBandAudioSource::atUnity() const noexcept
{
    return std::abs(baseRatio_  .load(std::memory_order_relaxed) - 1.0)  < 1.0e-6
        && std::abs(tempoFactor_.load(std::memory_order_relaxed) - 1.0f) < 1.0e-4f
        && std::abs(pitchScale_ .load(std::memory_order_relaxed) - 1.0f) < 1.0e-4f;
}

int RubberBandAudioSource::staleResamplerOutputLocked() const
{
    return (int) std::lround(staleResamplerOutputAt(stretcher_->getPitchScale(), stretcher_->getTimeRatio()));
}

double RubberBandAudioSource::staleResamplerOutputAt(double pitch, double time) const noexcept
{
    // The measured stale resampler fill (see prepareToPlay) in OUTPUT samples
    // at these ratios. Below 1.0 it sits in the song, so the speed stretches
    // it; above 1.0 it sits after the stretch and the resampler shrinks it by
    // the pitch scale. At 1.0 the resampler is not used.
    if (pitch < 1.0) return staleResamplerBelow_ * time;
    if (pitch > 1.0) return staleResamplerAbove_ / pitch;
    return 0.0;
}

int RubberBandAudioSource::stretcherLatencyLocked(int available) const noexcept
{
    // See getLatencyOutputSamples: the queued input at the current tempo, less
    // the ready output the audible position already took off.
    const double tempo = appliedTempo_ > 0.0 ? appliedTempo_ : 1.0;
    const double owed  = queuedInput_ / tempo - (double) available;
    return owed > 0.0 ? (int) std::lround(owed) : 0;
}

void RubberBandAudioSource::queuePushLocked(double input) noexcept
{
    queuedInput_ += input;
    if (queueCount_ > 0 && queueCount_ == kQueueCapacity)
    {
        // Full: fold into the newest entry rather than allocate.
        auto& last = queue_[(queueHead_ + queueCount_ - 1) % kQueueCapacity];
        last.input += input;
        return;
    }
    if (queueCount_ > 0)
    {
        auto& last = queue_[(queueHead_ + queueCount_ - 1) % kQueueCapacity];
        if (last.tempo == appliedTempo_) { last.input += input; return; }
    }
    queue_[(queueHead_ + queueCount_) % kQueueCapacity] = { input, appliedTempo_ };
    ++queueCount_;
}

void RubberBandAudioSource::queueConsumeOutputLocked(double output) noexcept
{
    // Each output sample stands for `tempo` input samples of the block it came
    // from; blocks come out in the order they went in.
    while (output > 0.0 && queueCount_ > 0)
    {
        auto&        head = queue_[queueHead_];
        const double t    = head.tempo > 0.0 ? head.tempo : 1.0;
        const double want = output * t;
        if (want < head.input)
        {
            head.input   -= want;
            queuedInput_ -= want;
            return;
        }
        output       -= head.input / t;
        queuedInput_ -= head.input;
        queueHead_    = (queueHead_ + 1) % kQueueCapacity;
        --queueCount_;
    }
    if (queueCount_ == 0) queuedInput_ = 0.0;
}

int RubberBandAudioSource::pullBlockSize() const noexcept
{
    return juce::jmin(pullBuffer_.getNumSamples(), deviceBlock_ > 0 ? deviceBlock_ : 1024);
}

void RubberBandAudioSource::resetStretcherLocked()
{
    if (stretcher_ && stretching_) stretcher_->reset();
    stretching_       = false;
    discardRemaining_ = 0;
    clearQueueLocked();
    publishReadAhead(0);
}

void RubberBandAudioSource::setBypass(bool bypassed)
{
    bypass_.store(bypassed, std::memory_order_release);
    resetStretcher();
}

void RubberBandAudioSource::beginStretchLocked()
{
    stretching_     = true;
    clearQueueLocked();

    // Rubber Band's real-time mode does no start compensation of its own: fed
    // cold, its first output fades in over half an analysis window. Feed it the
    // silence it asks for and drop the matching start delay of output, so the
    // first sample out is the inner's next sample at full level — continuous
    // with the pass-through block before it (or with the seek target).
    // Both values follow the ratios, which the caller has just applied.
    int pad           = (int) stretcher_->getPreferredStartPad();
    discardRemaining_ = (int) stretcher_->getStartDelay() + staleResamplerOutputLocked();

    const int chunk = pullBlockSize();
    if (chunk <= 0) return;
    pullBuffer_.clear(0, chunk);
    for (int c = 0; c < numChannels_; ++c)
        pushPtrs_[c] = pullBuffer_.getReadPointer(juce::jmin(c, pullBuffer_.getNumChannels() - 1));
    while (pad > 0)
    {
        const int n = juce::jmin(pad, chunk);
        stretcher_->process(pushPtrs_.data(), static_cast<size_t>(n), false);
        pad -= n;
    }
}

void RubberBandAudioSource::renderStretchedLocked(const juce::AudioSourceChannelInfo& info)
{
    const int  ch     = juce::jmin(numChannels_, info.buffer->getNumChannels());
    const int  needed = info.numSamples;
    int        produced = 0;

    while (produced < needed)
    {
        // 1) Push samples until rubberband has enough output available.
        // Bound the inner loop: a decoder underrun or a malformed input can
        // leave stretcher_->available() stuck at zero (not -1) indefinitely,
        // which would spin the audio thread. Sixteen pull blocks is more
        // than enough to fill any sane stretcher latency window; beyond
        // that we treat it as an underrun and emit silence for the rest.
        // A padded start (beginStretchLocked) needs its start delay on top:
        // up to a whole analysis window of input before the first kept sample,
        // more at a fast tempo, hence the extra allowance while it lasts.
        constexpr int kMaxPushIterations  = 16;
        constexpr int kMaxStartIterations = 64;
        const int     maxPushes = kMaxPushIterations + (discardRemaining_ > 0 ? kMaxStartIterations : 0);
        int pushIterations = 0;
        while (stretcher_->available() < (needed - produced) + discardRemaining_)
        {
            if (++pushIterations > maxPushes)
            {
                for (int c = 0; c < ch; ++c)
                    info.buffer->clear(c, info.startSample + produced, needed - produced);
                return;
            }

            const int pullBlock = pullBlockSize();

            juce::AudioSourceChannelInfo pull;
            pull.buffer      = &pullBuffer_;
            pull.startSample = 0;
            pull.numSamples  = pullBlock;
            pullBuffer_.clear(0, pullBlock);
            inner_->getNextAudioBlock(pull);

            for (int c = 0; c < numChannels_; ++c)
                pushPtrs_[c] = pullBuffer_.getReadPointer(juce::jmin(c, pullBuffer_.getNumChannels() - 1));

            stretcher_->process(pushPtrs_.data(),
                                static_cast<size_t>(pullBlock),
                                false);
            // Queued until it comes out, with the tempo it was pushed at.
            queuePushLocked((double) pullBlock);

            // Guard: if the inner is at EOF, rubberband eventually returns -1 from available().
            if (stretcher_->available() < 0) break;
        }

        const int avail = juce::jmax(0, stretcher_->available());

        for (int c = 0; c < numChannels_; ++c)
            retrievePtrs_[c] = retrieveBuffer_.getWritePointer(c);

        if (discardRemaining_ > 0)
        {
            // The padded start's delay: output that belongs to the padding.
            const int    drop    = juce::jmin(discardRemaining_, avail, retrieveBuffer_.getNumSamples());
            const size_t dropped = drop > 0 ? stretcher_->retrieve(retrievePtrs_.data(), static_cast<size_t>(drop)) : 0;
            if (dropped == 0)
            {
                for (int c = 0; c < ch; ++c)
                    info.buffer->clear(c, info.startSample + produced, needed - produced);
                return;
            }
            discardRemaining_ -= static_cast<int>(dropped);
            continue;
        }

        const int take  = juce::jmin(needed - produced, avail, retrieveBuffer_.getNumSamples());
        if (take <= 0)
        {
            // Underrun (EOF): zero the rest.
            for (int c = 0; c < ch; ++c)
                info.buffer->clear(c, info.startSample + produced, needed - produced);
            return;
        }

        const size_t got = stretcher_->retrieve(retrievePtrs_.data(), static_cast<size_t>(take));
        if (got == 0)
        {
            // Stretcher reported samples available but produced none — treat
            // as an underrun and zero-fill the remainder so the output buffer
            // does not contain stale data from a previous block.
            for (int c = 0; c < ch; ++c)
                info.buffer->clear(c, info.startSample + produced, needed - produced);
            return;
        }

        for (int c = 0; c < ch; ++c)
            info.buffer->copyFrom(c, info.startSample + produced,
                                  retrieveBuffer_, c, 0, static_cast<int>(got));
        produced += static_cast<int>(got);
        queueConsumeOutputLocked((double) got);
    }
}

void RubberBandAudioSource::setNextReadPosition(juce::int64 newPosition)
{
    // Seek arrives on a managed thread; reset() is not safe against the audio
    // thread's process()/retrieve(), nor against releaseResources() freeing
    // the stretcher underneath us — and the move and the reset are one step.
    repositionInner([this, newPosition] {
        if (inner_ != nullptr) inner_->setNextReadPosition(newPosition);
    });
}

juce::int64 RubberBandAudioSource::getNextReadPosition() const
{
    return inner_ ? inner_->getNextReadPosition() : 0;
}

juce::int64 RubberBandAudioSource::getTotalLength() const
{
    return inner_ ? inner_->getTotalLength() : 0;
}

bool RubberBandAudioSource::isLooping() const
{
    return inner_ && inner_->isLooping();
}

void RubberBandAudioSource::setLooping(bool shouldLoop)
{
    if (inner_) inner_->setLooping(shouldLoop);
}

int RubberBandAudioSource::getReadAheadOutputSamples() const noexcept
{
    // Polled at up to 250 Hz from the managed position timer. It reads the
    // value the audio thread last published rather than calling into the
    // stretcher: the old `if (! stretcher_) ... stretcher_->available()` was a
    // check-then-use that releaseResources() could invalidate in between,
    // dereferencing a freed stretcher on a device change. Lock-free by design
    // — taking stretcherMutex_ here would let a 250 Hz poll contend the audio
    // thread's own block lock.
    if (bypass_.load(std::memory_order_acquire)) return 0;
    return readAheadOut_.load(std::memory_order_acquire);
}

int RubberBandAudioSource::getLatencyOutputSamples() const noexcept
{
    // Same rules as getReadAheadOutputSamples: the published value, no lock.
    if (bypass_.load(std::memory_order_acquire)) return 0;
    return latencyOut_.load(std::memory_order_acquire);
}

} // namespace dotcharter
