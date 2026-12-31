// Test-only VST3 file with several plugins, in this order:
//   DcTestQuarter  effect, output = input x 0.25, 2 ms of latency at any rate
//   DcTestSynth    instrument, silent
//   DcTestShifting effect, output = input x 0.75. It starts with 10 samples of latency. When it gets its state
//                  it reports 240, and 400 ms later 480 without being asked.
//
// Written with JUCE's bundled VST3 SDK, because a JUCE plugin target makes files with one plugin only.
// Built into the build folder's test-plugins/, never shipped or installed. A copy with "Crash" in its file
// name ends the process as soon as somebody reads it, and one with "Hang" never answers.

#include <base/source/fstring.h>
#include <pluginterfaces/base/ibstream.h>
#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <pluginterfaces/vst/ivstevents.h>
#include <public.sdk/source/vst/vstcomponent.h>
#include <public.sdk/source/vst/vsteditcontroller.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstring>
#include <map>
#include <string>

// The SDK defines this id in a file that JUCE leaves out.
namespace Steinberg { DEF_CLASS_IID(IPlugView) }

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

struct Kind
{
    const char* name;
    const char* category;
    float gain;
    int id;
};

constexpr Kind Kinds[] = {
    { "DcTestQuarter", "Fx", 0.25f, 1 },
    { "DcTestSynth", "Instrument", 0.0f, 2 },
    { "DcTestShifting", "Fx", 0.75f, 3 },
};
constexpr int KindCount = 3;

FUID componentId(const Kind& kind) { return FUID(0x4A535443, 0x44435355, 0x49544500, (uint32) kind.id); }
FUID controllerId() { return FUID(0x4A535443, 0x44435355, 0x49544500, 0xFF); }

class Controller final : public EditController
{
public:
    tresult receiveText(const char8*) override
    {
        if (componentHandler) componentHandler->restartComponent(kLatencyChanged);
        return kResultOk;
    }
};

class Effect final : public Component, public IAudioProcessor
{
public:
    explicit Effect(const Kind& kind) : kind_(kind)
    {
        setControllerClass(controllerId());
        if (kind.id == 3) latency_ = 10;
    }

    ~Effect() override { stopTimer(); }

    tresult PLUGIN_API initialize(FUnknown* context) override
    {
        const auto result = Component::initialize(context);
        if (result != kResultOk) return result;
        if (kind_.id != 2)
            audioInputs.push_back(IPtr<Vst::Bus>(new AudioBus(STR16("In"), kMain, BusInfo::kDefaultActive, SpeakerArr::kStereo), false));
        audioOutputs.push_back(IPtr<Vst::Bus>(new AudioBus(STR16("Out"), kMain, BusInfo::kDefaultActive, SpeakerArr::kStereo), false));
        return kResultOk;
    }

    tresult PLUGIN_API terminate() override
    {
        stopTimer();
        return Component::terminate();
    }

    tresult PLUGIN_API getState(IBStream* stream) override
    {
        int32 id = kind_.id;
        return stream->write(&id, sizeof(id));
    }

    // Refuses the state of another plugin, so that a mix-up is seen.
    tresult PLUGIN_API setState(IBStream* stream) override
    {
        int32 id = 0;
        if (stream->read(&id, sizeof(id)) != kResultOk || id != kind_.id) return kResultFalse;
        if (kind_.id != 3) return kResultOk;
        reportLatency(240);
        stopTimer();
        timer_ = ::SetTimer(nullptr, 0, 400, [](HWND, UINT, UINT_PTR timer, DWORD)
        {
            const auto it = timers().find(timer);
            if (it == timers().end()) return;
            auto* effect = it->second;
            effect->stopTimer();
            effect->reportLatency(480);
        });
        timers()[timer_] = this;
        return kResultOk;
    }

    tresult PLUGIN_API setBusArrangements(SpeakerArrangement* in, int32 ins, SpeakerArrangement* out, int32 outs) override
    {
        const auto stereo = [](SpeakerArrangement* a, int32 n, int32 want) { return n == want && (n == 0 || a[0] == SpeakerArr::kStereo); };
        return stereo(in, ins, kind_.id == 2 ? 0 : 1) && stereo(out, outs, 1) ? kResultTrue : kResultFalse;
    }

    tresult PLUGIN_API getBusArrangement(BusDirection, int32 index, SpeakerArrangement& arrangement) override
    {
        if (index != 0) return kInvalidArgument;
        arrangement = SpeakerArr::kStereo;
        return kResultTrue;
    }

    tresult PLUGIN_API canProcessSampleSize(int32 size) override { return size == kSample32 ? kResultTrue : kResultFalse; }
    uint32 PLUGIN_API getLatencySamples() override { return latency_.load(); }

    tresult PLUGIN_API setupProcessing(ProcessSetup& setup) override
    {
        if (kind_.id == 1) latency_ = (uint32) (setup.sampleRate / 500.0 + 0.5);
        return kResultOk;
    }

    tresult PLUGIN_API setProcessing(TBool) override { return kResultOk; }
    uint32 PLUGIN_API getTailSamples() override { return 0; }

    tresult PLUGIN_API process(ProcessData& data) override
    {
        if (data.numOutputs == 0 || data.numSamples == 0) return kResultOk;
        auto& out = data.outputs[0];
        for (int32 channel = 0; channel < out.numChannels; ++channel)
        {
            const float* in = data.numInputs > 0 && channel < data.inputs[0].numChannels
                ? data.inputs[0].channelBuffers32[channel] : nullptr;
            for (int32 i = 0; i < data.numSamples; ++i)
                out.channelBuffers32[channel][i] = in != nullptr ? in[i] * kind_.gain : 0.0f;
        }
        return kResultOk;
    }

    OBJ_METHODS(Effect, Component)
    DEFINE_INTERFACES
        DEF_INTERFACE(IAudioProcessor)
    END_DEFINE_INTERFACES(Component)
    REFCOUNT_METHODS(Component)

private:
    static std::map<UINT_PTR, Effect*>& timers() { static std::map<UINT_PTR, Effect*> all; return all; }

    void stopTimer()
    {
        if (timer_ == 0) return;
        ::KillTimer(nullptr, timer_);
        timers().erase(timer_);
        timer_ = 0;
    }

    void reportLatency(uint32 samples)
    {
        latency_ = samples;
        sendTextMessage("latency");
    }

    const Kind& kind_;
    std::atomic<uint32> latency_{0};
    UINT_PTR timer_ = 0;
};

class Factory final : public IPluginFactory2
{
public:
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override
    {
        QUERY_INTERFACE(iid, obj, IPluginFactory2::iid, IPluginFactory2)
        QUERY_INTERFACE(iid, obj, IPluginFactory::iid, IPluginFactory)
        QUERY_INTERFACE(iid, obj, FUnknown::iid, FUnknown)
        *obj = nullptr;
        return kNoInterface;
    }

    uint32 PLUGIN_API addRef() override { return 1; } // static, lives as long as the module
    uint32 PLUGIN_API release() override { return 1; }

    tresult PLUGIN_API getFactoryInfo(PFactoryInfo* info) override
    {
        *info = PFactoryInfo("JuceSharp Tests", "", "", PFactoryInfo::kUnicode);
        return kResultOk;
    }

    int32 PLUGIN_API countClasses() override { return KindCount + 1; }

    tresult PLUGIN_API getClassInfo(int32 index, PClassInfo* info) override
    {
        PClassInfo2 full;
        const auto result = getClassInfo2(index, &full);
        if (result == kResultOk) *info = PClassInfo(full.cid, full.cardinality, full.category, full.name);
        return result;
    }

    tresult PLUGIN_API getClassInfo2(int32 index, PClassInfo2* info) override
    {
        if (index < 0 || index > KindCount) return kInvalidArgument;
        TUID cid;
        if (index == KindCount)
        {
            controllerId().toTUID(cid);
            *info = PClassInfo2(cid, PClassInfo::kManyInstances, kVstComponentControllerClass, "DcTestSuiteController",
                                0, "", "JuceSharp Tests", "1.0.0", kVstVersionString);
            return kResultOk;
        }
        const auto& kind = Kinds[index];
        componentId(kind).toTUID(cid);
        *info = PClassInfo2(cid, PClassInfo::kManyInstances, kVstAudioEffectClass, kind.name,
                            0, kind.category, "JuceSharp Tests", "1.0.0", kVstVersionString);
        return kResultOk;
    }

    tresult PLUGIN_API createInstance(FIDString cid, FIDString iid, void** obj) override
    {
        *obj = nullptr;
        const auto wanted = FUID::fromTUID(*reinterpret_cast<const TUID*>(cid));
        FUnknown* made = nullptr;
        if (wanted == controllerId()) made = static_cast<IEditController*>(new Controller());
        for (const auto& kind : Kinds)
            if (wanted == componentId(kind)) made = static_cast<IAudioProcessor*>(new Effect(kind));
        if (made == nullptr) return kNoInterface;
        const auto result = made->queryInterface(*reinterpret_cast<const TUID*>(iid), obj);
        made->release();
        return result;
    }
};

std::string moduleName;

} // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        char path[MAX_PATH] = {};
        ::GetModuleFileNameA(module, path, MAX_PATH);
        moduleName = std::string(path).substr(std::string(path).find_last_of("\\/") + 1);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) IPluginFactory* PLUGIN_API GetPluginFactory()
{
    // Not an access violation, because Windows could show a window for that.
    if (moduleName.find("Crash") != std::string::npos) ::TerminateProcess(::GetCurrentProcess(), 3);
    if (moduleName.find("Hang") != std::string::npos) ::Sleep(INFINITE);
    static Factory factory;
    return &factory;
}

extern "C" __declspec(dllexport) bool InitDll() { return true; }
extern "C" __declspec(dllexport) bool ExitDll() { return true; }
