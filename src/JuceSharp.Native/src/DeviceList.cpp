#include "DeviceList.h"

#include "ComScope.h"

#include <juce_audio_devices/juce_audio_devices.h>

#if JUCE_WINDOWS
 #include <mmdeviceapi.h>
#endif

namespace dotcharter
{

namespace
{

ListedDevices namesOf(juce::AudioIODeviceType& type, bool isInput)
{
    type.scanForDevices();
    return { type.getTypeName(), type.getDeviceNames(isInput), type.getDefaultDeviceIndex(isInput) };
}

#if JUCE_WINDOWS

template <typename T>
class ComPtr
{
public:
    ComPtr() = default;
    ~ComPtr() { if (p_ != nullptr) p_->Release(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T*  operator->() const noexcept { return p_; }
    T&  operator*()  const noexcept { return *p_; }
    /// Only for an empty pointer.
    T** put() noexcept { jassert(p_ == nullptr); return &p_; }

private:
    T* p_ = nullptr;
};

juce::String idOf(IMMDevice& device)
{
    WCHAR* id = nullptr;
    if (FAILED(device.GetId(&id)) || id == nullptr) return {};
    const juce::String s(id);
    CoTaskMemFree(id);
    return s;
}

/// The name as Windows shows it. False when the device can't be asked.
bool friendlyName(IMMDevice& device, juce::String& name)
{
    ComPtr<IPropertyStore> properties;
    if (FAILED(device.OpenPropertyStore(STGM_READ, properties.put()))) return false;

    const PROPERTYKEY key { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(properties->GetValue(key, &value)) && value.vt == VT_LPWSTR) name = value.pwszVal;
    PropVariantClear(&value);
    return true;
}

bool isOfFlow(IMMDevice& device, EDataFlow wanted)
{
    ComPtr<IMMEndpoint> endpoint;
    auto flow = eRender;   // what JUCE takes when a device doesn't say
    if (SUCCEEDED(device.QueryInterface(__uuidof(IMMEndpoint), (void**) endpoint.put()))) (void) endpoint->GetDataFlow(&flow);
    return flow == wanted;
}

/// In JUCE's order: the default device first, the others as Windows lists them,
/// and a number after a name that is there twice. The number is part of the name
/// a device is opened by, so the order must be the same.
juce::StringArray wasapiNames(bool isInput)
{
    juce::StringArray names;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**) enumerator.put()))) return names;

    const auto flow = isInput ? eCapture : eRender;
    juce::String defaultId;
    {
        ComPtr<IMMDevice> device;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eMultimedia, device.put()))) defaultId = idOf(*device);
    }

    ComPtr<IMMDeviceCollection> devices;
    UINT count = 0;
    if (FAILED(enumerator->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, devices.put()))
        || FAILED(devices->GetCount(&count))) return names;
    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IMMDevice> device;
        juce::String name;
        if (FAILED(devices->Item(i, device.put())) || ! isOfFlow(*device, flow) || ! friendlyName(*device, name)) continue;
        names.insert(idOf(*device) == defaultId ? 0 : -1, name);
    }
    names.appendNumbersToDuplicates(false, false);
    return names;
}

BOOL CALLBACK addDirectSoundName(LPGUID, LPCWSTR description, LPCWSTR, LPVOID list)
{
    auto& names = *static_cast<juce::StringArray*>(list);
    const auto plain = juce::String(description).trim();
    if (plain.isEmpty()) return TRUE;
    auto name = plain;
    for (int n = 2; names.contains(name); ++n) name = plain + " (" + juce::String(n) + ")";
    names.add(name);
    return TRUE;
}

/// Empty without DirectSound. The DLL is loaded once and stays, as JUCE has it.
juce::StringArray directSoundNames(bool isInput)
{
    using Enumerate = HRESULT (WINAPI*)(decltype(&addDirectSoundName), LPVOID);
    static const auto dll = LoadLibraryExW(L"dsound.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    juce::StringArray names;
    if (dll == nullptr) return names;
    const auto enumerate = reinterpret_cast<Enumerate>(reinterpret_cast<void*>(
        GetProcAddress(dll, isInput ? "DirectSoundCaptureEnumerateW" : "DirectSoundEnumerateW")));
    if (enumerate != nullptr) enumerate(&addDirectSoundName, &names);
    return names;
}

#endif

} // namespace

std::vector<ListedDevices> listDevices(bool isInput)
{
    const ComScope com;
    std::vector<ListedDevices> all;
#if JUCE_WINDOWS
    // The order and names of AudioDeviceManager::createAudioDeviceTypes. The
    // three WASAPI modes have the same devices.
    const auto wasapi = wasapiNames(isInput);
    for (const char* mode : { "Windows Audio", "Windows Audio (Exclusive Mode)", "Windows Audio (Low Latency Mode)" })
        all.push_back({ mode, wasapi, 0 });
    all.push_back({ "DirectSound", directSoundNames(isInput), 0 });
    // JUCE's ASIO type has no timer, and its scan only reads the registry.
    if (const std::unique_ptr<juce::AudioIODeviceType> asio { juce::AudioIODeviceType::createAudioIODeviceType_ASIO() })
        all.push_back(namesOf(*asio, isInput));
#else
    juce::AudioDeviceManager manager;
    juce::OwnedArray<juce::AudioIODeviceType> types;
    manager.createAudioDeviceTypes(types);
    for (auto* type : types) all.push_back(namesOf(*type, isInput));
#endif
    return all;
}

} // namespace dotcharter
