#include "dsp/NamAmpModule.h"
#include "dsp/Retirement.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace dcrig { extern void (*namLoadTestHook)(int); extern int namNonFiniteTestBlocks;
                  void namReportRetirementOverflowForTest(int pending, bool overflowed, std::atomic<bool>& wasOver); }
// Counts what the pretend callback allocates and frees through new and delete.
// That includes the free of a retired capture, which belongs to the worker.
namespace { thread_local bool inCallback = false; thread_local int callbackHeapCalls = 0; }
void* operator new(std::size_t size)
{
    if (inCallback) ++callbackHeapCalls;
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { if (inCallback && p != nullptr) ++callbackHeapCalls; std::free(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }

namespace {
std::mutex gate;
std::condition_variable changed;
int prepared = 0, completed = 0, allowed = 0;
void hook(int stage)
{
    std::unique_lock<std::mutex> lock(gate);
    if (stage == 1)
    {
        const int attempt = ++prepared;
        changed.notify_all();
        changed.wait(lock, [attempt] { return allowed >= attempt; });
    }
    else { ++completed; changed.notify_all(); }
}
void waitFor(int& counter, int value)
{
    std::unique_lock<std::mutex> lock(gate);
    if (!changed.wait_for(lock, std::chrono::seconds(60), [&] { return counter >= value; }))
    { std::fprintf(stderr, "NAM worker did not reach expected stage\n"); std::exit(2); }
}
void release(int attempt)
{
    std::lock_guard<std::mutex> lock(gate); allowed = attempt; changed.notify_all();
}
bool loaded(dcrig::DspModule& module)
{ float value = -1; return module.getParam("loaded", value) && value == 1.f; }

constexpr int kBlock = 256;

/// One block of 220 Hz through the module; returns the peak magnitude out.
float runBlock(dcrig::DspModule& module, double& phase)
{
    std::vector<float> buf((std::size_t) kBlock, 0.f);
    for (int i = 0; i < kBlock; ++i)
    {
        buf[(std::size_t) i] = 0.25f * (float) std::sin(phase);
        phase += 2.0 * 3.14159265358979323846 * 220.0 / 44100.0;
    }
    float* ch[1] = { buf.data() };
    module.process(ch, 1, kBlock);
    float peak = 0.f;
    for (float v : buf) { if (!std::isfinite(v)) return -1.f; peak = std::max(peak, std::fabs(v)); }
    return peak;
}

/// A capture names its own sample rate, and a shared capture is untrusted. A
/// huge finite rate overflowed the frame arithmetic in armRateAdaptation and
/// sized the resampler buffers from the overflow; the allocation threw on the
/// load worker's std::thread, where an escaping exception is std::terminate for
/// the whole host. It must load as a capture the module dry-bypasses, with
/// "rateMismatch" saying why, and the process must keep running.
///
/// Not vacuous: without the range check and the try/catch around the post-load
/// step this process dies inside the wait below.
int anAbsurdCaptureRateBypassesInsteadOfTerminating(const char* fixture)
{
    std::ifstream in(fixture, std::ios::binary);
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto brace = json.find('{');
    if (brace == std::string::npos) { std::fprintf(stderr, "fixture is not a JSON capture\n"); return 1; }
    json.insert(brace + 1, "\"sample_rate\": 1e12, ");
    const auto path = std::filesystem::temp_directory_path() / "juce_sharp_nam_absurd_rate.nam";
    { std::ofstream out(path, std::ios::binary | std::ios::trunc); out << json; }

    auto module = dcrig::createNamAmpModule();
    module->prepare(44100, 256, 1);
    module->setStringParam("modelPath", path.u8string().c_str());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (! loaded(*module) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    float mismatch = 0.f, resampling = 1.f;
    module->getParam("rateMismatch", mismatch);
    module->getParam("resampling", resampling);
    int rc = 0;
    if (! loaded(*module))
    { std::fprintf(stderr, "a capture declaring 1e12 Hz never finished loading\n"); rc = 1; }
    else if (mismatch != 1.f || resampling != 0.f)
    { std::fprintf(stderr, "a capture declaring 1e12 Hz was armed (rateMismatch %f, resampling %f) "
                           "instead of dry-bypassed\n", mismatch, resampling); rc = 1; }
    else
    {
        // The bypass is a wire: audio passes untouched and nothing is allocated
        // for the absurd rate.
        double phase = 0.0;
        const float peak = runBlock(*module, phase);
        if (! (peak > 0.2f && peak < 0.3f))
        { std::fprintf(stderr, "the bypassed capture did not pass audio dry (peak %f)\n", peak); rc = 1; }
    }
    module.reset();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return rc;
}

/// W4-D34. The neural stage is UNTRUSTED by this engine's own definition, and
/// AmpFace::processPost is five recursive Biquads. A non-finite sample out of
/// NeuralAudio latched all five permanently — and AmpFace::reset() is only
/// reached from NamAmpModule::reset(), which by this repo's rule has exactly one
/// caller — so the amp went silent for the session with nothing saying why. The
/// module's INPUT was already scrubbed and the chain scrubs after the module;
/// the gap was precisely between the model and the face.
///
/// Not vacuous: without the scrub the recovery peak is 0.0 for ever (the final
/// clamp turns the latched NaN into silence), and this returns 1.
int neuralNaNCannotLatchTheAmpFace(dcrig::DspModule& module)
{
    // AWAY FROM FLAT FIRST. At its default tone settings the face's shelves and
    // peak are designed at 0 dB, i.e. as identity biquads with no feedback path
    // at all — a NaN passes through one sample and is gone, and the probe reads
    // green with or without the scrub. The whole hazard is the RECURSION, so the
    // filters have to be recursive for this to test anything.
    for (const char* id : { "bass", "mid", "treble", "presence", "resonance" })
        module.setParam(id, 1.0f);

    double phase = 0.0;
    for (int i = 0; i < 8; ++i) runBlock(module, phase);     // settle
    const float before = runBlock(module, phase);
    if (!(before > 1e-4f))
    { std::fprintf(stderr, "the amp was already silent before the probe (%f)\n", before); return 1; }

    dcrig::namNonFiniteTestBlocks = 1;                        // one bad sample
    const float during = runBlock(module, phase);
    if (during < 0.f)
    { std::fprintf(stderr, "a non-finite sample reached the module's OUTPUT\n"); return 1; }

    float after = 0.f;
    for (int i = 0; i < 8; ++i) after = std::max(after, runBlock(module, phase));
    if (!(after > 1e-4f))
    {
        std::fprintf(stderr, "one non-finite sample out of the capture silenced the amp face "
                             "for good (peak %f after %f before)\n", after, before);
        return 1;
    }
    return 0;
}

/// W4-D37. sweep() only claims items whose use_count() == 1; anything it cannot
/// claim used to be destroyed by ordinary member destruction of ~RetirementQueue,
/// dropping a reference that may not be the last one — which re-creates the exact
/// "the callback runs a NeuralAudio destructor" failure this class exists to
/// eliminate. The quoted guarantee ("the chain's remove barrier means no audio
/// block still references this module") is a safety claim about another class
/// with no assertion behind it. A leak beats a free on the audio thread.
///
/// Not vacuous: without the leak the destructor below runs inside the scope and
/// `died` is true while the reader still holds its reference.
int aQueueDestroyedUnderAReaderLeaksRatherThanFrees()
{
    struct Heavy
    {
        bool* died = nullptr;
        std::vector<float> payload;
        ~Heavy() { if (died != nullptr) *died = true; }
    };

    bool died = false;
    std::shared_ptr<Heavy> readersCopy;
    const unsigned long leaked0 = dcdsp::RetirementQueue<Heavy>::leakedForTest();
    {
        dcdsp::RetirementQueue<Heavy> queue;
        auto held = std::make_shared<Heavy>();
        held->died = &died;
        held->payload.assign(64 * 1024, 0.f);
        readersCopy = held;                 // "the callback copied the snapshot"
        queue.retire(std::move(held));
        if (queue.sweep() != 1)
        { std::fprintf(stderr, "sweep claimed an object the reader still holds\n"); return 1; }
    }                                       // ~RetirementQueue, reader still holding
    if (died)
    { std::fprintf(stderr, "~RetirementQueue dropped the LAST reference to an object a reader "
                           "still held — the reader's release would have run the destructor\n"); return 1; }
    if (dcdsp::RetirementQueue<Heavy>::leakedForTest() != leaked0 + 1)
    { std::fprintf(stderr, "the leak was not counted, so nobody can ever see it\n"); return 1; }

    readersCopy.reset();                    // the reader lets go; the leak stays a leak
    if (died)
    { std::fprintf(stderr, "the leaked object was freed after all\n"); return 1; }
    return 0;
}

/// W4-D38 part 1: what the QUEUE actually does, which is not what it says.
///
/// RetirementQueue raises `overflow_` past kSoftCap so a caller can SEE that the
/// unbounded queue is filling — the one thing its own comment says was missing
/// ("unbounded with no way to SEE it is the part that was wrong"). Nothing ever
/// called takeOverflowWarning(), so that was still true.
///
/// Its doc says "edge-triggered, so a caller can log once per excursion instead
/// of once per retire". It is NOT: `retire()` sets the flag on EVERY retire
/// while size > kSoftCap, so taking it per retire logs per retire. This case was
/// written expecting the doc and caught it, and it now asserts the behaviour in
/// the direction that is TRUE so the next reader is not misled.
int theQueueRaisesItsOverflowFlagPerRetireNotPerExcursion()
{
    dcdsp::RetirementQueue<int> queue;
    const int cap = dcdsp::RetirementQueue<int>::kSoftCap;

    for (int i = 0; i < cap; ++i)
    {
        queue.retire(std::make_shared<int>(i));
        if (queue.takeOverflowWarning())
        { std::fprintf(stderr, "the queue flagged overflow at or below its soft cap\n"); return 1; }
    }

    queue.retire(std::make_shared<int>(cap));
    if (! queue.takeOverflowWarning())
    { std::fprintf(stderr, "no overflow flag one past the soft cap - the one thing that makes "
                           "an unbounded queue visible never fires\n"); return 1; }

    queue.retire(std::make_shared<int>(cap + 1));
    if (! queue.takeOverflowWarning())
    { std::fprintf(stderr, "the queue no longer re-raises its overflow flag per retire. That is "
                           "an improvement and matches its own doc - move the latch out of "
                           "NamAmpModule's reportRetirementOverflowIfAny and delete this case\n");
      return 1; }
    return 0;
}

/// W4-D38 part 2: the MODULE's latch. One message per excursion, and a new
/// excursion speaks again.
///
/// The de-duplication lives in namamp rather than in the queue because the queue
/// is not this module's to change — and the layering is better this way: the
/// queue reports a STATE, the logger decides how often to speak about it.
int theOverflowWarningIsReportedOncePerExcursion()
{
    const int cap = dcdsp::RetirementQueue<int>::kSoftCap;
    const unsigned long before = dcrig::namOverflowWarningsForTest();
    std::atomic<bool> wasOver{ false };

    for (int i = 1; i <= cap; ++i)
        dcrig::namReportRetirementOverflowForTest(i, false, wasOver);
    if (dcrig::namOverflowWarningsForTest() != before)
    { std::fprintf(stderr, "a warning was reported at or below the soft cap\n"); return 1; }

    // One excursion: the queue flags every retire, the module speaks ONCE.
    for (int i = cap + 1; i <= cap + 12; ++i)
        dcrig::namReportRetirementOverflowForTest(i, true, wasOver);
    if (dcrig::namOverflowWarningsForTest() != before + 1)
    { std::fprintf(stderr, "twelve retires inside ONE excursion produced more than one warning - "
                           "a user arrowing through a model list would get a line per "
                           "selection\n"); return 1; }

    // The sweeper drains back to the cap: the latch re-arms, quietly.
    dcrig::namReportRetirementOverflowForTest(cap, false, wasOver);
    if (dcrig::namOverflowWarningsForTest() != before + 1)
    { std::fprintf(stderr, "draining back to the cap emitted a warning of its own\n"); return 1; }

    // ...and a SECOND excursion speaks again. Without this the "once" above
    // would be satisfied by a latch that never re-arms and warns exactly once
    // for the life of the process.
    dcrig::namReportRetirementOverflowForTest(cap + 1, true, wasOver);
    if (dcrig::namOverflowWarningsForTest() != before + 2)
    { std::fprintf(stderr, "a SECOND excursion past the soft cap did not warn - the latch never "
                           "re-arms\n"); return 1; }
    return 0;
}

/// The message thread and the worker can both retire a capture at the same
/// moment. That is still one excursion and one message.
int twoThreadsReportOneExcursionOnce()
{
    const int over = dcdsp::RetirementQueue<int>::kSoftCap + 1;
    constexpr int kRounds = 20000;
    std::atomic<bool> wasOver{ false };
    std::atomic<int> round{ 0 }, finished{ 0 };
    const unsigned long before = dcrig::namOverflowWarningsForTest();
    const auto reporter = [&]
    {
        for (int i = 1; i <= kRounds; ++i)
        {
            while (round.load() < i) {}
            dcrig::namReportRetirementOverflowForTest(over, true, wasOver);
            ++finished;
        }
    };
    std::thread one(reporter), two(reporter);
    for (int i = 1; i <= kRounds; ++i)
    {
        wasOver = false;
        round = i;
        while (finished.load() < 2 * i) {}
    }
    one.join(); two.join();
    const unsigned long warnings = dcrig::namOverflowWarningsForTest() - before;
    if (warnings != (unsigned long) kRounds)
    { std::fprintf(stderr, "two threads gave %lu messages for %d excursions\n", warnings, kRounds); return 1; }
    return 0;
}

// ---- damaged captures and switching (DotCharter #2333) -------------------

float status(dcrig::DspModule& module, const char* id)
{ float value = -1.f; return module.getParam(id, value) ? value : -1.f; }

/// Plays a sine through a module the way the callback does and keeps the output.
struct Player
{
    dcrig::DspModule& module;
    double rate;
    double phase = 0.0;
    std::vector<float> in, out;

    void block()
    {
        std::vector<float> buf((std::size_t) kBlock);
        for (float& v : buf)
        {
            v = 0.25f * (float) std::sin(phase);
            phase += 2.0 * 3.14159265358979323846 * 220.0 / rate;
        }
        in.insert(in.end(), buf.begin(), buf.end());
        float* ch[1] = { buf.data() };
        inCallback = true;
        module.process(ch, 1, kBlock);
        inCallback = false;
        out.insert(out.end(), buf.begin(), buf.end());
    }
    void blocks(int n) { for (int i = 0; i < n; ++i) block(); }

    /// Keeps playing until the latest capture is loaded or refused.
    bool untilSettled()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        do
        {
            block();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (std::chrono::steady_clock::now() > deadline)
            { std::fprintf(stderr, "a capture never finished loading\n"); return false; }
        }
        while (status(module, "loading") != 0.f);
        return true;
    }

    /// Waits without playing, as with a closed device.
    bool untilSettledInSilence()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (status(module, "loading") != 0.f && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return loaded(module);
    }

    /// The largest jump between two neighbouring samples from `from` on. A click is one big jump.
    float largestStep(std::size_t from) const
    {
        float step = 0.f;
        for (std::size_t i = std::max<std::size_t>(from, 1); i < out.size(); ++i)
            step = std::max(step, std::fabs(out[i] - out[i - 1]));
        return step;
    }
    /// The longest run of samples from `from` on that are exactly the input.
    int longestDryRun(std::size_t from) const
    {
        int run = 0, longest = 0;
        for (std::size_t i = from; i < out.size(); ++i)
        { run = out[i] == in[i] ? run + 1 : 0; longest = std::max(longest, run); }
        return longest;
    }
};

std::string readAll(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

/// A file in the temp folder that is gone again at the end of the test.
struct TempFile
{
    std::filesystem::path path;
    TempFile(const char* name, const std::string& content)
        : path(std::filesystem::temp_directory_path() / (std::string("juce_sharp_nam_2333_") + name))
    { std::ofstream(path, std::ios::binary | std::ios::trunc) << content; }
    ~TempFile() { std::error_code ec; std::filesystem::remove(path, ec); }
    std::string text() const { return path.u8string(); }
};

std::string numbers(int count)
{
    std::string list = "[";
    for (int i = 0; i < count; ++i) list += i == 0 ? "0.1" : ", 0.1";
    return list + "]";
}

/// An .aidax capture with LSTM layers of 12 and the given numbers of weights in
/// the last of them and in the output layer.
std::string layeredCapture(int layers, int input, int state, int biases, int output)
{
    std::string json = "{\"in_shape\": [null, null, 1], \"layers\": [";
    for (int i = 0; i < layers; ++i)
    {
        const bool last = i == layers - 1;
        json += "{\"type\": \"lstm\", \"activation\": \"\", \"shape\": [null, null, 12], \"weights\": [["
                + numbers(last ? input : 48) + "], [" + numbers(last ? state : 576) + "], "
                + numbers(last ? biases : 48) + "]}, ";
    }
    return json + "{\"type\": \"dense\", \"activation\": \"\", \"shape\": [null, null, 1], \"weights\": [["
           + numbers(output) + "], [0.1]]}]}";
}

/// The checks before a load must not refuse a capture that is fine.
int aGoodCaptureIsNotRefused(const std::string& good)
{
    const auto folder = std::filesystem::path(good).parent_path();
    std::string json = readAll((folder / "BossWN-nano.nam").string());
    json.insert(json.find('{') + 1, "\"training\": {\"architecture\": \"LSTM\", \"config\": {}}, ");
    const TempFile withNotes("notes.nam", json);
    const TempFile oneLayer("one.aidax", layeredCapture(1, 48, 576, 48, 12));
    const TempFile twoLayers("two.aidax", layeredCapture(2, 576, 576, 48, 12));
    const std::string published = (folder / "tw40_blues_deluxe_deerinkstudios.json").string();
    for (const std::string& path : { withNotes.text(), oneLayer.text(), twoLayers.text(), published })
    {
        auto module = dcrig::createNamAmpModule();
        module->prepare(48000, kBlock, 1);
        Player player{ *module, 48000.0 };
        module->setStringParam("modelPath", path.c_str());
        if (! player.untilSettledInSilence())
        { std::fprintf(stderr, "%s: a good capture was refused\n", path.c_str()); return 1; }
    }
    return 0;
}

/// A capture that can't be loaded takes the old one out: "loaded" is 0,
/// "loadFailed" is 1 and the sound passes through. A good one after it plays.
int aCaptureThatCannotLoadUnloadsTheOldOne(const std::string& good)
{
    const std::string json = readAll(good);
    std::string fewWeights = json;
    const auto weights = fewWeights.find("\"weights\"");
    const auto open = fewWeights.find('[', weights), close = fewWeights.find(']', open);
    if (weights == std::string::npos || open == std::string::npos || close == std::string::npos)
    { std::fprintf(stderr, "the fixture has no weights\n"); return 1; }
    fewWeights.replace(open, close - open, "[0.1, 0.2");

    const TempFile damaged("damaged.nam", json.substr(0, json.size() / 2));
    const TempFile empty("empty.nam", "");
    const TempFile sound("sound.nam", std::string("RIFF\x24\0\0\0WAVEfmt ", 16) + std::string(4096, '\x7f'));
    const TempFile otherJson("other.nam", "{\"name\": \"not a capture\"}");
    const TempFile tooFewWeights("few.nam", fewWeights);
    const TempFile shortInput("input.aidax", layeredCapture(1, 47, 576, 48, 12));
    const TempFile shortState("state.aidax", layeredCapture(1, 48, 575, 48, 12));
    const TempFile shortBiases("biases.aidax", layeredCapture(1, 48, 576, 47, 12));
    const TempFile shortOutput("output.aidax", layeredCapture(1, 48, 576, 48, 11));
    const TempFile shortSecond("second.aidax", layeredCapture(2, 48, 576, 48, 12));
    // Deep enough to overflow the stack of anything that calls itself per level.
    const std::string deep = "\"nested\": " + std::string(200000, '[') + std::string(200000, ']') + ", ";
    std::string deepNam = json, deepLayered = layeredCapture(1, 48, 576, 48, 12);
    deepNam.insert(deepNam.find('{') + 1, deep);
    deepLayered.insert(1, deep);
    const TempFile nested("nested.nam", deepNam);
    const TempFile nestedLayered("nested.aidax", deepLayered);
    const std::string missing = damaged.text() + ".missing.nam";

    for (const std::string& bad : { damaged.text(), empty.text(), sound.text(), otherJson.text(),
                                    tooFewWeights.text(), missing, shortInput.text(), shortState.text(),
                                    shortBiases.text(), shortOutput.text(), shortSecond.text(),
                                    nested.text(), nestedLayered.text() })
    {
        auto module = dcrig::createNamAmpModule();
        module->prepare(44100, kBlock, 1);
        Player player{ *module, 44100.0 };
        module->setStringParam("modelPath", good.c_str());
        if (! player.untilSettled()) return 1;
        if (! loaded(*module) || status(*module, "loadFailed") != 0.f)
        { std::fprintf(stderr, "the good capture did not load\n"); return 1; }
        player.blocks(20);

        module->setStringParam("modelPath", bad.c_str());
        if (! player.untilSettled()) return 1;
        if (loaded(*module) || status(*module, "loadFailed") != 1.f)
        { std::fprintf(stderr, "%s: loaded %f, loadFailed %f after a failed load\n", bad.c_str(),
                       status(*module, "loaded"), status(*module, "loadFailed")); return 1; }
        const std::size_t from = player.out.size();
        player.blocks(4);
        if (player.longestDryRun(from) != 4 * kBlock || module->latencySamples() != 0)
        { std::fprintf(stderr, "%s: the old capture plays on\n", bad.c_str()); return 1; }

        // A new device rate loads the file again. It fails again and must not stay "loading".
        module->prepare(48000, kBlock, 1);
        if (! player.untilSettled()) return 1;
        if (loaded(*module) || status(*module, "loadFailed") != 1.f || status(*module, "rateMismatch") != 0.f)
        { std::fprintf(stderr, "%s: wrong status after a new device rate\n", bad.c_str()); return 1; }

        module->setStringParam("modelPath", good.c_str());
        if (! player.untilSettled()) return 1;
        const std::size_t again = player.out.size();
        player.blocks(20);
        if (! loaded(*module) || status(*module, "loadFailed") != 0.f || player.longestDryRun(again) > 8)
        { std::fprintf(stderr, "%s: a good capture after it does not play\n", bad.c_str()); return 1; }

        module->setStringParam("modelPath", bad.c_str());
        if (! player.untilSettled()) return 1;
        module->setStringParam("modelPath", "");
        if (status(*module, "loadFailed") != 0.f || status(*module, "loading") != 0.f)
        { std::fprintf(stderr, "an empty path still reports a failed load\n"); return 1; }
    }
    return 0;
}

/// Between two working captures there is neither dry sound nor a click, and the
/// callback neither allocates nor frees.
int switchingHasNoDrySoundAndNoClick(const std::string& a, const std::string& b, double rate)
{
    auto module = dcrig::createNamAmpModule();
    module->prepare(rate, kBlock, 1);
    Player player{ *module, rate };
    float steady = 0.f;
    for (const std::string& path : { a, b })
    {
        module->setStringParam("modelPath", path.c_str());
        if (! player.untilSettled()) return 1;
        player.blocks(100);
        const std::size_t from = player.out.size();
        player.blocks(100);
        steady = std::max(steady, player.largestStep(from));
    }

    callbackHeapCalls = 0;
    const std::size_t from = player.out.size();
    for (int i = 0; i < 12; ++i)
    {
        module->setStringParam("modelPath", (i % 2 == 0 ? a : b).c_str());
        if (! player.untilSettled()) return 1;
        if (! loaded(*module)) { std::fprintf(stderr, "a switch ended without a capture\n"); return 1; }
        player.blocks(30 + i);
    }
    const float step = player.largestStep(from);
    const int dry = player.longestDryRun(from);
    std::printf("switching at %.0f Hz: largest step %f (steady %f), longest dry run %d, heap calls %d\n",
                rate, step, steady, dry, callbackHeapCalls);
    if (dry > 8) { std::fprintf(stderr, "dry sound between two captures\n"); return 1; }
    if (step > steady * 1.1f) { std::fprintf(stderr, "a click between two captures\n"); return 1; }
    if (callbackHeapCalls != 0) { std::fprintf(stderr, "the callback used the heap\n"); return 1; }
    return 0;
}

/// The old capture plays unchanged until the new one takes over within one short
/// fade, and from then on the new one sounds exactly as if it had been alone.
int aSwitchHasNoGap(const std::string& a, const std::string& b, double rate)
{
    auto module = dcrig::createNamAmpModule();
    auto onlyA = dcrig::createNamAmpModule();
    auto onlyB = dcrig::createNamAmpModule();
    Player player{ *module, rate }, playerA{ *onlyA, rate }, playerB{ *onlyB, rate };
    for (Player* p : { &player, &playerA, &playerB }) p->module.prepare(rate, kBlock, 1);
    module->setStringParam("modelPath", a.c_str());
    onlyA->setStringParam("modelPath", a.c_str());
    onlyB->setStringParam("modelPath", b.c_str());
    for (Player* p : { &player, &playerA, &playerB }) if (! p->untilSettledInSilence()) return 1;

    player.blocks(50);
    module->setStringParam("modelPath", b.c_str());
    if (! player.untilSettled()) return 1;
    player.blocks(50);

    const std::size_t total = player.out.size();
    playerA.blocks((int) (total / kBlock));
    std::size_t from = 0;
    while (from < total && player.out[from] == playerA.out[from]) ++from;
    if (from == total) { std::fprintf(stderr, "the new capture never played\n"); return 1; }

    // The new capture begins with the block in which the sound changes first.
    const std::size_t start = from / kBlock * kBlock;
    for (std::size_t i = 0; i < start; ++i) playerB.phase += 2.0 * 3.14159265358979323846 * 220.0 / rate;
    playerB.blocks((int) ((total - start) / kBlock));
    std::size_t silent = 0;
    while (silent < playerB.out.size() && playerB.out[silent] == 0.f) ++silent;
    if (from - start < silent)
    { std::fprintf(stderr, "the fade began before the new capture gave sound\n"); return 1; }
    std::size_t to = total;
    while (to > from && player.out[to - 1] == playerB.out[to - 1 - start]) --to;

    int outside = 0;
    for (std::size_t i = from; i < to; ++i)
    {
        const float old = playerA.out[i], next = playerB.out[i - start], v = player.out[i];
        if (v < std::min(old, next) - 1e-6f || v > std::max(old, next) + 1e-6f) ++outside;
    }
    std::printf("switching at %.0f Hz: %d samples between the two captures, %d of them outside\n",
                rate, (int) (to - from), outside);
    if ((double) (to - from) > 0.005 * rate + 2.0 || outside != 0)
    { std::fprintf(stderr, "a gap between two captures\n"); return 1; }

    // Without a callback nothing can fade. The new capture is there all the same.
    module->setStringParam("modelPath", a.c_str());
    onlyA->setStringParam("modelPath", "");
    onlyA->setStringParam("modelPath", a.c_str());
    if (! player.untilSettledInSilence() || ! playerA.untilSettledInSilence()) return 1;
    playerA.phase = player.phase;
    player.block(); playerA.block();   // the output level still moves in the first block
    const std::size_t atPlayer = player.out.size(), atA = playerA.out.size();
    player.blocks(20); playerA.blocks(20);
    if (! std::equal(player.out.begin() + (std::ptrdiff_t) atPlayer, player.out.end(),
                     playerA.out.begin() + (std::ptrdiff_t) atA))
    { std::fprintf(stderr, "a switch without a running callback did not end with the new capture\n"); return 1; }
    return 0;
}

/// Between the engine rate and the capture's rate no gap opens up, whatever the
/// block size. The conversion used to run dry shortly after every load.
int theRateConversionNeverRunsDry(const std::string& good)
{
    for (double rate : { 44100.0, 88200.0, 96000.0, 192000.0, 22050.0 })
        for (int size : { 1, 16, 64, 250, 256 })
        {
            auto module = dcrig::createNamAmpModule();
            module->prepare(rate, size, 1);
            module->setStringParam("modelPath", good.c_str());
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (! loaded(*module) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            bool started = false;
            int zeros = 0;
            for (int at = 0; at < (int) rate / 2; at += size)
            {
                float buf[kBlock];
                for (int i = 0; i < size; ++i)
                    buf[i] = 0.2f + 0.1f * (float) std::sin(2.0 * 3.14159265358979323846 * 220.0 * (at + i) / rate);
                float* ch[1] = { buf };
                module->process(ch, 1, size);
                for (int i = 0; i < size; ++i)
                {
                    if (buf[i] != 0.f) started = true;
                    else if (started) ++zeros;
                }
            }
            if (! started || zeros > 1)
            { std::fprintf(stderr, "%.0f Hz, blocks of %d: %d empty samples in the sound\n", rate, size, zeros); return 1; }
        }
    return 0;
}

/// A quick series, with a damaged file in between, ends with the last capture.
/// DotCharter #2489. The first sample after a pause must be at the new level: `paused` renders a loud
/// module that was turned down in a pause, `settled` the same one turned down several blocks earlier.
int aPauseEndsAtTheNewLevel(const std::string& capture)
{
    for (const char* knob : { "outputDb", "inputDb", "gain", "master" })
    {
        const bool face = std::string(knob) == "gain" || std::string(knob) == "master";
        const auto run = [&](bool pause)
        {
            auto module = dcrig::createNamAmpModule();
            module->prepare(48000, 256, 1);
            module->setStringParam("modelPath", capture.c_str());
            for (int i = 0; i < 6000 && ! loaded(*module); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            // The capture hears silence until the pause, so its memory is the same in both runs.
            std::vector<float> block(256);
            float* channels[] = { block.data() };
            const auto play = [&](float level)
            {
                std::fill(block.begin(), block.end(), level);
                inCallback = true;
                module->process(channels, 1, 256);
                inCallback = false;
            };
            play(0.0f);
            module->setParam(knob, face ? 0.2f : -24.0f);
            if (pause) module->startAtTargets();
            else for (int i = 0; i < 100; ++i) play(0.0f);
            play(0.2f);
            return block;
        };
        // Silence moves a recurrent capture a little, so the comparison allows for that.
        const auto paused = run(true), settled = run(false);
        float worst = 0.0f, loudest = 0.0f;
        for (size_t i = 0; i < paused.size(); ++i)
        {
            worst = std::max(worst, std::abs(paused[i] - settled[i]));
            loudest = std::max(loudest, std::abs(settled[i]));
        }
        std::printf("after a pause, %s: off by %g of %g\n", knob, worst, loudest);
        if (loudest == 0.0f || worst > 0.1f * loudest || callbackHeapCalls != 0)
        { std::fprintf(stderr, "after a pause, %s starts at the old level\n", knob); return 1; }
    }
    return 0;
}

int aQuickSeriesEndsWithTheLastCapture(const std::string& a, const std::string& b)
{
    const TempFile damaged("series.nam", "{\"architecture\": \"LSTM\", ");
    auto module = dcrig::createNamAmpModule();
    auto onlyA = dcrig::createNamAmpModule();
    auto onlyB = dcrig::createNamAmpModule();
    Player player{ *module, 44100.0 }, playerA{ *onlyA, 44100.0 }, playerB{ *onlyB, 44100.0 };
    for (Player* p : { &player, &playerA, &playerB }) p->module.prepare(44100, kBlock, 1);
    onlyA->setStringParam("modelPath", a.c_str());
    onlyB->setStringParam("modelPath", b.c_str());
    module->setStringParam("modelPath", a.c_str());
    for (Player* p : { &player, &playerA, &playerB }) if (! p->untilSettled()) return 1;

    for (int gapMs : { 0, 1, 4, 9 })
    {
        for (const std::string& path : { b, damaged.text(), a, b, std::string(), a, b, a, damaged.text(), b })
        {
            module->setStringParam("modelPath", path.c_str());
            player.block();
            std::this_thread::sleep_for(std::chrono::milliseconds(gapMs));
        }
        if (! player.untilSettled()) return 1;
        if (! loaded(*module) || status(*module, "loadFailed") != 0.f)
        { std::fprintf(stderr, "the last capture of a quick series is not loaded\n"); return 1; }
        player.blocks(100);
        playerA.blocks(100); playerB.blocks(100);
        for (Player* p : { &player, &playerA, &playerB }) { p->phase = 0.0; p->blocks(200); }
        double toA = 0.0, toB = 0.0;
        for (std::size_t back = 1; back <= 50 * (std::size_t) kBlock; ++back)
        {
            const double v = player.out[player.out.size() - back];
            toA += std::pow(v - playerA.out[playerA.out.size() - back], 2);
            toB += std::pow(v - playerB.out[playerB.out.size() - back], 2);
        }
        if (! (toB < 0.01 * toA))
        { std::fprintf(stderr, "a quick series did not end with its last capture (%g to the last, %g to the other)\n",
                       toB, toA); return 1; }
    }
    return 0;
}
}
int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    dcrig::namLoadTestHook = hook;
    auto module = dcrig::createNamAmpModule();
    module->prepare(44100, 256, 1); // include post-loader resampler preparation
    module->setStringParam("modelPath", argv[1]);
    waitFor(prepared, 1);
    module->setStringParam("modelPath", "");
    release(1); waitFor(completed, 1);
    if (loaded(*module)) { std::fprintf(stderr, "cleared capture was republished\n"); return 1; }

    module->setStringParam("modelPath", argv[1]);
    waitFor(prepared, 2);
    module->setStringParam("modelPath", argv[1]); // supersedes after expensive preparation
    release(2); waitFor(completed, 2); waitFor(prepared, 3);
    if (loaded(*module)) { release(3); std::fprintf(stderr, "superseded capture was published\n"); return 1; }
    release(3); waitFor(completed, 3);
    if (!loaded(*module)) { std::fprintf(stderr, "latest capture never published\n"); return 1; }

    // The loader hook is done with; the remaining probes drive the audio path.
    dcrig::namLoadTestHook = nullptr;
    if (neuralNaNCannotLatchTheAmpFace(*module) != 0) return 1;
    module.reset();

    if (anAbsurdCaptureRateBypassesInsteadOfTerminating(argv[1]) != 0) return 1;

    const std::string first = argv[1];
    const std::string second = (std::filesystem::path(first).parent_path() / "BossLSTM-2x8.nam").string();
    if (aCaptureThatCannotLoadUnloadsTheOldOne(first) != 0) return 1;
    if (aGoodCaptureIsNotRefused(first) != 0) return 1;
    for (double rate : { 44100.0, 48000.0, 96000.0 })
        if (switchingHasNoDrySoundAndNoClick(first, second, rate) != 0
            || aSwitchHasNoGap(first, second, rate) != 0) return 1;
    if (theRateConversionNeverRunsDry(first) != 0) return 1;
    if (aPauseEndsAtTheNewLevel(first) != 0) return 1;
    if (aQuickSeriesEndsWithTheLastCapture(first, second) != 0) return 1;

    if (aQueueDestroyedUnderAReaderLeaksRatherThanFrees() != 0) return 1;
    if (theQueueRaisesItsOverflowFlagPerRetireNotPerExcursion() != 0) return 1;
    if (theOverflowWarningIsReportedOncePerExcursion() != 0) return 1;
    if (twoThreadsReportOneExcursionOnce() != 0) return 1;

    std::puts("PASS: NAM clear and superseding requests cannot publish stale prepared captures");
    std::puts("PASS: a non-finite sample out of the capture cannot latch the amp face");
    std::puts("PASS: a capture declaring an absurd sample rate dry-bypasses instead of terminating");
    std::puts("PASS: a capture that cannot load unloads the old one and passes the sound through");
    std::puts("PASS: a good capture is not refused");
    std::puts("PASS: switching captures has no dry sound, no click and no heap use in the callback");
    std::puts("PASS: a switch has no gap, and both captures sound as if they were alone");
    std::puts("PASS: the rate conversion never runs dry");
    std::puts("PASS: after a pause the capture starts at its new level");
    std::puts("PASS: a quick series of switches ends with the last capture");
    std::puts("PASS: a retirement queue destroyed under a reader leaks instead of freeing");
    std::puts("PASS: the queue re-raises its overflow flag per retire (its doc says otherwise)");
    std::puts("PASS: namamp reports the soft-cap warning once per excursion, and re-arms");
    std::puts("PASS: two threads in one excursion give one warning");
    return 0;
}
