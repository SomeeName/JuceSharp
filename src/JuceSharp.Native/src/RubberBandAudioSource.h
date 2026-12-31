#pragma once

#include <juce_audio_basics/juce_audio_basics.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "SeekGate.h"

namespace RubberBand { class RubberBandStretcher; }

namespace dotcharter {

/// JUCE PositionableAudioSource adapter around RubberBand::RubberBandStretcher.
/// Pulls from an inner PositionableAudioSource and stretches/shifts on the fly.
///
/// Conventions:
///   * timeRatio = output_duration / input_duration. To play 2x faster, pass 0.5.
///   * pitchScale = output_frequency / input_frequency. Use pow(2, semitones/12).
///   * baseRatio is the SR-conversion ratio (fileSr / devSr). Effective time
///     ratio sent to rubberband is baseRatio * userTempoRatio.
class RubberBandAudioSource : public juce::PositionableAudioSource
{
public:
    /// `engineQuality` points at the OWNING ENGINE's quality flag (0 = Finer,
    /// 1 = Faster), read at prepareToPlay when the stretcher is constructed.
    /// It used to be a process-global, so `dca_engine_set_stretch_quality`
    /// ignored its handle and re-voiced every OTHER engine in the process
    /// along with the one the caller named. Null means Finer.
    RubberBandAudioSource(juce::PositionableAudioSource* inner,
                          bool                           deleteInnerWhenRemoved,
                          int                            numChannels,
                          const std::atomic<int>*        engineQuality = nullptr);
    ~RubberBandAudioSource() override;

    void prepareToPlay(int blockSize, double sampleRate) override;
    void releaseResources() override;
    void getNextAudioBlock(const juce::AudioSourceChannelInfo& info) override;

    void setNextReadPosition(juce::int64 newPosition) override;
    juce::int64 getNextReadPosition()    const override;
    juce::int64 getTotalLength()         const override;
    bool        isLooping()              const override;
    void        setLooping(bool shouldLoop) override;

    /// Read-ahead samples currently buffered inside Rubber Band, in output
    /// (device-rate) samples. 0 when the fast-bypass path is active or before
    /// any audio has been pulled. Used by the host to compensate the audible
    /// playback position so the playhead doesn't drift when tempo != 1.
    int getReadAheadOutputSamples() const noexcept;

    /// The stretcher's own processing latency (ABI v54, DotCharter #1239), in
    /// output samples at the CURRENT tempo: times tempo / device rate it is the
    /// song time between the read-ahead-compensated position and the song
    /// actually coming out. It is the input the stretcher has taken but not yet
    /// turned into output (its input buffer and analysis window, which
    /// available() does not count).
    ///
    /// Counted, not estimated. Since the padded start, every pushed block is
    /// queued with the tempo it was pushed at, and every kept output sample
    /// consumes tempo-at-push input samples from the oldest block (output is
    /// made in order). The padded start aligns the first kept output sample
    /// with the first real input sample, so the input left queued is exactly
    /// how far the output trails the inner — through a tempo change too, which
    /// a single "window at the current ratio" figure gets wrong until the old
    /// audio has drained. Reported as queuedInput / tempo - available: the
    /// audible position already took available * tempo off, so the two
    /// together subtract the queued input exactly. The same count works for R2
    /// and R3 at any ratio and pitch (their buffering differs). Measured against
    /// the heard song by the RtStretcherLatencyMatchesTheHeardSong* scenarios.
    /// 0 when the fast-bypass path is active or before any audio was pulled.
    /// Lock-free: the value the audio thread last published.
    int getLatencyOutputSamples() const noexcept;

    /// A second home for the published read-ahead and latency: the engine's
    /// stem-group stretcher mirrors them into the engine, so a grouped source
    /// reads them without touching this object. Control thread: set before
    /// this source is added to a mixer, cleared after it was removed. Null =
    /// no mirror.
    void setReadAheadMirror(std::atomic<int>* readAhead, std::atomic<int>* latency = nullptr) noexcept
    {
        latencyMirror_.store(latency, std::memory_order_release);
        readAheadMirror_.store(readAhead, std::memory_order_release);
    }

    /// Which Rubber Band engine the stretcher was actually built with at the
    /// last prepareToPlay: true = R2 (Faster), false = R3 (Finer). Test hook —
    /// the choice is otherwise invisible from outside, which is how a
    /// process-global quality flag went unnoticed.
    bool preparedWithFasterEngineForTest() const noexcept
    { return preparedFaster_; }

    /// Test hook: whether there is a stretcher at all. No block may be running.
    bool holdsStretcherForTest() const noexcept { return stretcher_ != nullptr; }
    /// Test hook: how many stretchers were built so far.
    int buildsForTest() const noexcept { return builds_; }

    /// Most recently applied user tempo factor (1.0 = normal speed).
    float currentTempoFactor() const noexcept { return tempoFactor_.load(std::memory_order_relaxed); }

    /// Device sample rate used at last prepareToPlay; 0 if not prepared.
    double currentDeviceSampleRate() const noexcept { return deviceSampleRate_; }

    /// Source-rate ratio (fileSr/devSr). Multiplied into the effective time ratio.
    void setBaseRatio    (double r) noexcept;
    /// User tempo factor: 1.0 = normal, 2.0 = twice as fast. Maps to 1/r time ratio.
    void setTempoFactor  (float  f) noexcept;
    /// Pitch shift in semitones; rubberband uses pitch scale = 2^(st/12).
    void setPitchSemitones(float st) noexcept;

    /// Force pass-through mode (skips Rubber Band entirely, just calls
    /// inner->getNextAudioBlock). Used when this source has been re-routed
    /// into a stem group whose shared stretcher handles tempo/pitch for
    /// the whole group — we still need the per-source chain for volume /
    /// gain but must NOT apply per-source time stretching.
    /// CONTROL THREAD: it also resets the stretcher (see repositionInner) —
    /// whatever it held stops being the song's continuation once the inner
    /// plays on without it. A prepareToPlay while bypassed releases the
    /// stretcher, one while not bypassed builds it again.
    void setBypass(bool bypassed);

    /// CONTROL THREAD, before anything plays this source: the gate that leaves it
    /// out of a block while a seek of several sources moves it.
    void setSeekGate(const SeekGate& gate) noexcept { seekGate_ = &gate; }
    SeekGate::Ticket& seekTicket() noexcept { return seekTicket_; }

    /// CONTROL THREAD: whether the next block goes through Rubber Band, which then
    /// holds audio of the inner. False: blocks are passed through.
    bool stretches() const noexcept { return stretching_.load() || ! atUnity(); }

    /// CONTROL THREAD. Moves the inner through `move` (a transport seek or
    /// stop) and resets the stretcher in ONE step under stretcherMutex_, so
    /// no audio block can run between the two: one that did would either keep
    /// pre-seek audio in the stretcher or drop post-seek audio from it.
    /// Before JuceSharp #32 the transport seek never reached the stretcher at
    /// all, so a seek while slowed played out the pre-seek read-ahead.
    /// Not on the audio thread, deliberately: Rubber Band's R3 reset() is NOT
    /// real-time safe (BinClassifier::reset frees and reallocates — the RT
    /// gate caught it). The callback waits on this lock for one transport
    /// move plus one reset per seek, which is what a seek always cost here.
    template <typename Move>
    void repositionInner(Move&& move)
    {
        std::lock_guard<std::mutex> lk(stretcherMutex_);
        move();
        resetStretcherLocked();
    }
    /// repositionInner with nothing to move: a stem-group stretcher whose
    /// stems were seeked one by one.
    void resetStretcher() { repositionInner([] {}); }

    /// Global toggle for the stretcher engine. False (default) selects
    /// Rubber Band R3 (Finer); true selects R2 (Faster). Affects sources
    /// constructed *after* the call — existing instances keep their
    /// current engine until prepareToPlay is invoked again. The host
    /// flips this when stems are loaded so 5+ concurrent stretchers fit
    /// inside the audio thread's CPU budget. It is PER ENGINE: see the ctor.

private:
    /// The owning engine's quality flag; see the constructor.
    const std::atomic<int>*                       engineQuality_ = nullptr;
    bool                                          preparedFaster_ = false;
    int                                           builds_ = 0;   ///< under stretcherMutex_

    /// No rate conversion, speed or pitch change is set.
    bool atUnity() const noexcept;
    void applyRatiosLocked();
    /// Grows every Rubber Band buffer that a later ratio change could grow
    /// (on the audio thread) to its largest size now, on the control thread,
    /// and leaves the stretcher reset at 1.0 / 1.0. prepareToPlay, on a
    /// stretcher the callback cannot see yet (no lock needed).
    static void presizeForRatioRange(RubberBand::RubberBandStretcher& s, int numChannels, int chunk);
    /// A padded start of `s` at `pitch` and speed 1 fed a noise burst; channel
    /// 0 of the output, start delay dropped. Control thread (allocates).
    static std::vector<float> renderProbe(RubberBand::RubberBandStretcher& s, int numChannels, int chunk,
                                          double pitch);
    /// How many samples `late` runs behind `reference` (cross-correlation).
    static int probeLag(const std::vector<float>& late, const std::vector<float>& reference);
    /// What prepareToPlay's probe depends on; its answers are cached per key
    /// for the process (control thread only, own mutex).
    struct StaleKey { int sampleRate, channels; bool faster; int chunk, maxProcess; };
    static bool lookupStale(const StaleKey& k, double& below, double& above);
    static void storeStale(const StaleKey& k, double below, double above);
    /// The stale resampler fill a restart begins with, in output samples at the
    /// applied ratios (see prepareToPlay). Caller holds stretcherMutex_.
    int staleResamplerOutputLocked() const;
    /// The same at the given pitch scale and time ratio.
    double staleResamplerOutputAt(double pitch, double time) const noexcept;
    /// Measured in prepareToPlay, in the resampler's input samples, for each
    /// side of pitch 1.0. Guarded by stretcherMutex_.
    double staleResamplerBelow_ = 0.0;
    double staleResamplerAbove_ = 0.0;

    /// The stretch path of getNextAudioBlock. Caller must hold stretcherMutex_.
    void renderStretchedLocked(const juce::AudioSourceChannelInfo& info);
    /// Start stretching a CLEAN stretcher from the inner's current position:
    /// pad its input with the silence Rubber Band asks for and arrange to drop
    /// the matching start delay. Caller holds stretcherMutex_.
    void beginStretchLocked();
    /// Back to a clean stretcher (nothing pushed since). Caller holds the
    /// lock. NEVER on the audio thread — see repositionInner.
    void resetStretcherLocked();
    /// Frees the stretcher and its buffers. Caller holds the lock.
    void releaseStretcherLocked();
    int  pullBlockSize() const noexcept;

    /// True once the stretcher has consumed the inner since its last reset.
    /// The inner is then read past what the listener has heard and the
    /// stretcher's read-ahead IS the song's next audio, so every block goes
    /// through it — at unity too — until the next reset (JuceSharp #32).
    /// False: reset or freshly built, nothing pushed; the unity fast path may
    /// run. Written only under stretcherMutex_.
    std::atomic<bool>                             stretching_ { false };
    /// Output samples still to drop after a padded start (getStartDelay()).
    int                                           discardRemaining_ = 0;

    juce::PositionableAudioSource*                inner_;
    bool                                          deleteInner_;
    int                                           numChannels_ = 2;
    double                                        deviceSampleRate_ = 0.0;
    int                                           deviceBlock_ = 0;

    /// Guards stretcher_'s LIFETIME. prepareToPlay constructs it and
    /// releaseResources resets it (both on the device thread, at every device
    /// change), while the audio thread is inside getNextAudioBlock using it.
    /// Uncontended in steady state — the only contenders are device (re)start,
    /// a seek or stop (repositionInner: one transport move plus one reset) and
    /// a stem-group bypass change, and the 250 Hz position poll deliberately
    /// does NOT take it (see readAheadOut_), so it can never stall the audio
    /// thread for longer than one of those.
    mutable std::mutex                            stretcherMutex_;
    std::unique_ptr<RubberBand::RubberBandStretcher> stretcher_;

    /// Read-ahead buffered inside Rubber Band, in output samples, PUBLISHED by
    /// the audio thread once per block. getReadAheadOutputSamples() reads this
    /// instead of calling stretcher_->available() from the polling thread —
    /// that call used to dereference the unique_ptr with nothing stopping
    /// releaseResources() from resetting it mid-call.
    std::atomic<int>                              readAheadOut_ { 0 };
    std::atomic<std::atomic<int>*>                readAheadMirror_ { nullptr };
    /// The stretcher latency, published next to the read-ahead (and 0 wherever
    /// the read-ahead is published as 0: nothing is being stretched there).
    std::atomic<int>                              latencyOut_ { 0 };
    std::atomic<std::atomic<int>*>                latencyMirror_ { nullptr };
    /// Stores readAheadOut_, latencyOut_ and, when set, their mirrors. Every
    /// publish goes here.
    void publishReadAhead(int samples, int latency = 0) noexcept
    {
        readAheadOut_.store(samples, std::memory_order_release);
        latencyOut_.store(latency, std::memory_order_release);
        if (auto* mirror = readAheadMirror_.load(std::memory_order_acquire))
            mirror->store(samples, std::memory_order_release);
        if (auto* mirror = latencyMirror_.load(std::memory_order_acquire))
            mirror->store(latency, std::memory_order_release);
    }
    /// The current latency from the queue below. Audio thread, under the lock.
    int stretcherLatencyLocked(int available) const noexcept;
    /// The real input pushed since the padded start and not yet turned into
    /// kept output, oldest first, each block with the tempo it was pushed at
    /// (see getLatencyOutputSamples). A fixed ring: no allocation on the audio
    /// thread. A block that would overflow it is merged into the newest entry
    /// (at 0.1x a full analysis window is about a dozen blocks, far below the
    /// capacity). Touched only under stretcherMutex_.
    struct QueuedInput { double input; double tempo; };
    static constexpr int                          kQueueCapacity = 256;
    QueuedInput                                   queue_[kQueueCapacity] {};
    int                                           queueHead_  = 0;
    int                                           queueCount_ = 0;
    double                                        queuedInput_ = 0.0;
    /// The tempo the last applyRatiosLocked set (what the stretcher runs at).
    double                                        appliedTempo_ = 1.0;
    void clearQueueLocked() noexcept { queueHead_ = 0; queueCount_ = 0; queuedInput_ = 0.0; }
    void queuePushLocked(double input) noexcept;
    void queueConsumeOutputLocked(double output) noexcept;
    /// A ratio change: the newest `input` samples (not analysed yet) are
    /// counted at `tempo` from now on.
    void retagNewestLocked(double input, double tempo) noexcept;

    juce::AudioBuffer<float>                      pullBuffer_;
    juce::AudioBuffer<float>                      retrieveBuffer_;
    std::vector<float*>                           pullPtrs_;
    std::vector<const float*>                     pushPtrs_;
    std::vector<float*>                           retrievePtrs_;

    std::atomic<double>                           baseRatio_   { 1.0 };
    std::atomic<float>                            tempoFactor_ { 1.0f };
    std::atomic<float>                            pitchScale_  { 1.0f };
    std::atomic<bool>                             dirty_       { true };
    std::atomic<bool>                             bypass_      { false };
    const SeekGate*                               seekGate_ = nullptr;
    SeekGate::Ticket                              seekTicket_  { 0 };
};

} // namespace dotcharter
