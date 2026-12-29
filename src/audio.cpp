#include "audio.hpp"

#include "log.hpp"

#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>

#include <algorithm>
#include <cmath>

namespace dar {
namespace {

const PROPERTYKEY PKEY_Device_FriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd,
     {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    explicit ComPtr(T* ptr) : ptr_(ptr) {}
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    T** put() {
        reset();
        return &ptr_;
    }
    explicit operator bool() const { return ptr_ != nullptr; }
    void attach(T* ptr) {
        reset();
        ptr_ = ptr;
    }
    T* detach() {
        T* ptr = ptr_;
        ptr_ = nullptr;
        return ptr;
    }
    void reset() {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    T* ptr_ = nullptr;
};

struct ComInitializer {
    bool initialized = false;
    ComInitializer() {
        const HRESULT hr =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~ComInitializer() {
        if (initialized) {
            CoUninitialize();
        }
    }
};

ComPtr<IMMDeviceEnumerator> deviceEnumerator() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    const HRESULT result = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        IID_PPV_ARGS(enumerator.put()));
    if (FAILED(result) || !enumerator) {
        logHResult("CoCreateInstance(MMDeviceEnumerator)", result);
        enumerator.reset();
    }
    return enumerator;
}

std::wstring deviceId(IMMDevice* device) {
    LPWSTR id = nullptr;
    const HRESULT result = device ? device->GetId(&id) : E_POINTER;
    if (FAILED(result) || !id) {
        logHResult("IMMDevice::GetId", result);
        if (id) {
            CoTaskMemFree(id);
        }
        return L"";
    }
    std::wstring idText = id;
    CoTaskMemFree(id);
    return idText;
}

std::wstring deviceName(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    const HRESULT openResult =
        device ? device->OpenPropertyStore(STGM_READ, store.put()) : E_POINTER;
    if (FAILED(openResult) || !store) {
        logWarning("could not open a playback device property store");
        return L"";
    }
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring result;
    const HRESULT valueResult =
        store->GetValue(PKEY_Device_FriendlyName, &value);
    if (SUCCEEDED(valueResult) && value.vt == VT_LPWSTR && value.pwszVal) {
        result = value.pwszVal;
    } else {
        logWarning("could not read a playback device friendly name");
    }
    const HRESULT clearResult = PropVariantClear(&value);
    if (FAILED(clearResult)) {
        logHResult("PropVariantClear", clearResult);
    }
    return result;
}

ComPtr<IMMDevice> defaultDevice(ERole role) {
    ComPtr<IMMDevice> device;
    auto enumerator = deviceEnumerator();
    if (enumerator) {
        const HRESULT result = enumerator->GetDefaultAudioEndpoint(
            eRender, role, device.put());
        if (FAILED(result) || !device) {
            logHResult("GetDefaultAudioEndpoint", result);
            device.reset();
        }
    }
    return device;
}

bool defaultDeviceIdForRole(ERole role, std::wstring& id) {
    id.clear();
    auto device = defaultDevice(role);
    if (!device) {
        return false;
    }
    id = deviceId(device.get());
    return !id.empty();
}

std::wstring processBaseName(DWORD processId) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 processId);
    if (!process) {
        logWindowsError("OpenProcess for an audio session", GetLastError());
        return L"";
    }
    wchar_t path[MAX_PATH * 4] = {};
    DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    std::wstring result;
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
        result.assign(path, size);
        const size_t slash = result.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            result = result.substr(slash + 1);
        }
    }
    if (result.empty()) {
        logWindowsError("QueryFullProcessImageNameW", GetLastError());
    }
    if (!CloseHandle(process)) {
        logWindowsError("CloseHandle for an audio session process",
                        GetLastError());
    }
    return toLower(result);
}

}  // namespace

// This interface must have external linkage and must not use
// __declspec(novtable). With internal linkage, GCC devirtualized the
// SetDefaultEndpoint call to __cxa_pure_virtual, crashing on switch.
struct IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT,
                                                        WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*,
                                                      WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT,
                                                          REFERENCE_TIME*,
                                                          REFERENCE_TIME*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR,
                                                          REFERENCE_TIME*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL,
                                                       const PROPERTYKEY&,
                                                       PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL,
                                                       const PROPERTYKEY&,
                                                       PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, BOOL) = 0;
};

namespace {

const CLSID CLSID_PolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e,
    {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
const IID IID_IPolicyConfig = {
    0xf8679f50, 0x850a, 0x41cf,
    {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

}  // namespace

bool enumeratePlaybackDevices(std::vector<AudioDeviceInfo>& devices,
                              bool includeInactive) {
    devices.clear();
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while enumerating devices");
        return false;
    }
    auto enumerator = deviceEnumerator();
    if (!enumerator) {
        return false;
    }
    ComPtr<IMMDeviceCollection> collection;
    const DWORD stateMask =
        DEVICE_STATE_ACTIVE |
        (includeInactive ? (DEVICE_STATE_UNPLUGGED | DEVICE_STATE_NOTPRESENT)
                         : 0);
    const HRESULT enumResult = enumerator->EnumAudioEndpoints(
        eRender, stateMask, collection.put());
    if (FAILED(enumResult) || !collection) {
        logHResult("EnumAudioEndpoints for playback devices", enumResult);
        return false;
    }
    UINT count = 0;
    const HRESULT countResult = collection->GetCount(&count);
    if (FAILED(countResult)) {
        logHResult("IMMDeviceCollection::GetCount", countResult);
        return false;
    }
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        const HRESULT itemResult = collection->Item(i, device.put());
        if (FAILED(itemResult) || !device) {
            logHResult("IMMDeviceCollection::Item", itemResult);
            devices.clear();
            return false;
        }
        DWORD state = 0;
        const HRESULT stateResult = device->GetState(&state);
        if (FAILED(stateResult)) {
            logHResult("IMMDevice::GetState", stateResult);
            devices.clear();
            return false;
        }
        AudioDeviceInfo info;
        info.id = deviceId(device.get());
        info.name = deviceName(device.get());
        info.active = state == DEVICE_STATE_ACTIVE;
        if (info.id.empty()) {
            devices.clear();
            return false;
        }
        if (info.name.empty()) {
            info.name = info.id;
        }
        devices.push_back(info);
    }
    std::sort(devices.begin(), devices.end(),
              [](const AudioDeviceInfo& a, const AudioDeviceInfo& b) {
                  if (a.active != b.active) {
                      return a.active;
                  }
                  return a.name < b.name;
              });
    return true;
}

bool defaultPlaybackDeviceId(std::wstring& id) {
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while reading the default device");
        id.clear();
        return false;
    }
    return defaultDeviceIdForRole(eConsole, id);
}

bool defaultPlaybackDeviceInfo(std::wstring& id, std::wstring& name) {
    id.clear();
    name.clear();
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while reading the default device");
        return false;
    }
    auto device = defaultDevice(eConsole);
    if (!device) {
        return false;
    }
    id = deviceId(device.get());
    name = deviceName(device.get());
    return !id.empty();
}

bool setDefaultPlaybackDevice(const std::wstring& deviceIdValue) {
    if (deviceIdValue.empty()) {
        logError("refusing to set an empty default playback device");
        return false;
    }
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while setting the default device");
        return false;
    }

    std::wstring previousConsole;
    std::wstring previousMultimedia;
    const bool havePreviousConsole =
        defaultDeviceIdForRole(eConsole, previousConsole);
    const bool havePreviousMultimedia =
        defaultDeviceIdForRole(eMultimedia, previousMultimedia);

    ComPtr<IPolicyConfig> policy;
    const HRESULT createResult = CoCreateInstance(
        CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, IID_IPolicyConfig,
        reinterpret_cast<void**>(policy.put()));
    if (FAILED(createResult) || !policy) {
        logHResult("CoCreateInstance(IPolicyConfig)", createResult);
        return false;
    }

    const HRESULT console = policy->SetDefaultEndpoint(
        deviceIdValue.c_str(), eConsole);
    if (FAILED(console)) {
        logHResult("IPolicyConfig::SetDefaultEndpoint(eConsole)", console);
        return false;
    }
    const HRESULT multimedia = policy->SetDefaultEndpoint(
        deviceIdValue.c_str(), eMultimedia);
    if (FAILED(multimedia)) {
        logHResult("IPolicyConfig::SetDefaultEndpoint(eMultimedia)",
                   multimedia);
        if (havePreviousConsole) {
            const HRESULT rollback = policy->SetDefaultEndpoint(
                previousConsole.c_str(), eConsole);
            if (FAILED(rollback)) {
                logHResult("rollback of eConsole default device", rollback);
            } else {
                logWarning("rolled back eConsole after eMultimedia failed");
            }
        } else {
            logError("eConsole changed but eMultimedia failed, and the "
                     "previous eConsole device is unknown");
        }
        return false;
    }

    std::wstring actualConsole;
    std::wstring actualMultimedia;
    if (!defaultDeviceIdForRole(eConsole, actualConsole) ||
        !defaultDeviceIdForRole(eMultimedia, actualMultimedia) ||
        actualConsole != deviceIdValue ||
        actualMultimedia != deviceIdValue) {
        logError("default playback device verification failed after setting "
                 "eConsole and eMultimedia");
        if (havePreviousConsole && havePreviousMultimedia) {
            const HRESULT rollbackConsole = policy->SetDefaultEndpoint(
                previousConsole.c_str(), eConsole);
            const HRESULT rollbackMultimedia = policy->SetDefaultEndpoint(
                previousMultimedia.c_str(), eMultimedia);
            if (FAILED(rollbackConsole) || FAILED(rollbackMultimedia)) {
                logError("rollback after default device verification failure "
                         "also failed");
            }
        }
        return false;
    }
    return true;
}

namespace {

bool activateEndpointVolume(IMMDevice* device,
                            ComPtr<IAudioEndpointVolume>& volume) {
    const HRESULT result = device->Activate(
        __uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(volume.put()));
    if (FAILED(result) || !volume) {
        logHResult("IMMDevice::Activate(IAudioEndpointVolume)", result);
        volume.reset();
        return false;
    }
    return true;
}

}  // namespace

bool getDefaultVolume(float& volume, bool& muted, std::wstring& name) {
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while reading volume");
        return false;
    }
    auto device = defaultDevice(eConsole);
    if (!device) {
        return false;
    }
    name = deviceName(device.get());
    if (name.empty()) {
        name = deviceId(device.get());
    }
    ComPtr<IAudioEndpointVolume> endpointVolume;
    if (!activateEndpointVolume(device.get(), endpointVolume)) {
        return false;
    }
    BOOL muteValue = FALSE;
    const HRESULT volumeResult =
        endpointVolume->GetMasterVolumeLevelScalar(&volume);
    if (FAILED(volumeResult)) {
        logHResult("GetMasterVolumeLevelScalar", volumeResult);
        return false;
    }
    const HRESULT muteResult = endpointVolume->GetMute(&muteValue);
    if (FAILED(muteResult)) {
        logHResult("IAudioEndpointVolume::GetMute", muteResult);
        return false;
    }
    if (!std::isfinite(volume) || volume < 0.0f || volume > 1.0f) {
        logError("Windows returned an invalid master volume value");
        return false;
    }
    muted = muteValue != FALSE;
    return true;
}

bool setDefaultVolume(float volume) {
    if (!std::isfinite(volume)) {
        logError("refusing to set a non-finite master volume");
        return false;
    }
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while setting volume");
        return false;
    }
    auto device = defaultDevice(eConsole);
    if (!device) {
        return false;
    }
    ComPtr<IAudioEndpointVolume> endpointVolume;
    if (!activateEndpointVolume(device.get(), endpointVolume)) {
        return false;
    }
    volume = std::max(0.0f, std::min(1.0f, volume));
    const HRESULT result =
        endpointVolume->SetMasterVolumeLevelScalar(volume, nullptr);
    if (FAILED(result)) {
        logHResult("SetMasterVolumeLevelScalar", result);
        return false;
    }
    return true;
}

bool setDefaultMuted(bool muted) {
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while setting mute");
        return false;
    }
    auto device = defaultDevice(eConsole);
    if (!device) {
        return false;
    }
    ComPtr<IAudioEndpointVolume> endpointVolume;
    if (!activateEndpointVolume(device.get(), endpointVolume)) {
        return false;
    }
    const HRESULT result =
        endpointVolume->SetMute(muted ? TRUE : FALSE, nullptr);
    if (FAILED(result)) {
        logHResult("IAudioEndpointVolume::SetMute", result);
        return false;
    }
    return true;
}

bool activeNonEdgeAudioProcessIds(std::set<DWORD>& processIds) {
    processIds.clear();
    ComInitializer com;
    if (!com.initialized) {
        logError("COM initialization failed while reading audio sessions");
        return false;
    }
    auto enumerator = deviceEnumerator();
    if (!enumerator) {
        return false;
    }
    ComPtr<IMMDeviceCollection> collection;
    const HRESULT enumResult = enumerator->EnumAudioEndpoints(
        eRender, DEVICE_STATE_ACTIVE, collection.put());
    if (FAILED(enumResult) || !collection) {
        logHResult("EnumAudioEndpoints for audio sessions", enumResult);
        return false;
    }

    const DWORD ownProcessId = GetCurrentProcessId();
    UINT deviceCount = 0;
    const HRESULT deviceCountResult = collection->GetCount(&deviceCount);
    if (FAILED(deviceCountResult)) {
        logHResult("IMMDeviceCollection::GetCount for sessions",
                   deviceCountResult);
        return false;
    }
    for (UINT i = 0; i < deviceCount; ++i) {
        ComPtr<IMMDevice> device;
        const HRESULT itemResult = collection->Item(i, device.put());
        if (FAILED(itemResult) || !device) {
            logHResult("IMMDeviceCollection::Item for sessions", itemResult);
            processIds.clear();
            return false;
        }
        ComPtr<IAudioSessionManager2> manager;
        const HRESULT managerResult = device->Activate(
            __uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(manager.put()));
        if (FAILED(managerResult) || !manager) {
            logHResult("IMMDevice::Activate(IAudioSessionManager2)",
                       managerResult);
            processIds.clear();
            return false;
        }
        ComPtr<IAudioSessionEnumerator> sessions;
        const HRESULT sessionsResult =
            manager->GetSessionEnumerator(sessions.put());
        if (FAILED(sessionsResult) || !sessions) {
            logHResult("GetSessionEnumerator", sessionsResult);
            processIds.clear();
            return false;
        }
        int sessionCount = 0;
        const HRESULT sessionCountResult = sessions->GetCount(&sessionCount);
        if (FAILED(sessionCountResult) || sessionCount < 0) {
            logHResult("IAudioSessionEnumerator::GetCount",
                       sessionCountResult);
            processIds.clear();
            return false;
        }
        for (int j = 0; j < sessionCount; ++j) {
            ComPtr<IAudioSessionControl> control;
            const HRESULT sessionResult = sessions->GetSession(j, control.put());
            if (FAILED(sessionResult) || !control) {
                logHResult("IAudioSessionEnumerator::GetSession",
                           sessionResult);
                processIds.clear();
                return false;
            }
            AudioSessionState state = AudioSessionStateInactive;
            const HRESULT stateResult = control->GetState(&state);
            if (FAILED(stateResult)) {
                logHResult("IAudioSessionControl::GetState", stateResult);
                processIds.clear();
                return false;
            }
            if (state != AudioSessionStateActive) {
                continue;
            }
            ComPtr<IAudioSessionControl2> control2;
            const HRESULT queryResult =
                control->QueryInterface(IID_PPV_ARGS(control2.put()));
            if (FAILED(queryResult) || !control2) {
                logHResult("QueryInterface(IAudioSessionControl2)",
                           queryResult);
                processIds.clear();
                return false;
            }
            DWORD processId = 0;
            const HRESULT processResult = control2->GetProcessId(&processId);
            if (FAILED(processResult)) {
                logHResult("IAudioSessionControl2::GetProcessId",
                           processResult);
                processIds.clear();
                return false;
            }
            if (processId == 0 || processId == ownProcessId) {
                continue;
            }
            const std::wstring baseName = processBaseName(processId);
            if (baseName == L"msedge.exe" || baseName == L"fxsound.exe") {
                continue;
            }
            if (baseName.empty()) {
                logWarning("could not identify an active audio process; "
                           "treating it as a non-Edge process");
            }
            processIds.insert(processId);
        }
    }
    return true;
}

namespace {

class AudioNotificationClient final : public IMMNotificationClient,
                                      public IAudioSessionNotification,
                                      public IAudioSessionEvents,
                                      public IAudioEndpointVolumeCallback {
public:
    AudioNotificationClient(HWND window, UINT message, UINT volumeMessage)
        : window_(window), message_(message), volumeMessage_(volumeMessage) {}

    void notify() const { post(message_); }
    void notifyVolume() const { post(volumeMessage_); }

    void post(UINT message) const {
        if (window_ && IsWindow(window_) &&
            !PostMessageW(window_, message, 0, 0)) {
            logWindowsError("PostMessageW for an audio change",
                            GetLastError());
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,
                                             void** object) override {
        if (!object) {
            return E_POINTER;
        }
        if (iid == __uuidof(IUnknown) ||
            iid == __uuidof(IMMNotificationClient)) {
            *object = static_cast<IMMNotificationClient*>(this);
        } else if (iid == __uuidof(IAudioSessionNotification)) {
            *object = static_cast<IAudioSessionNotification*>(this);
        } else if (iid == __uuidof(IAudioSessionEvents)) {
            *object = static_cast<IAudioSessionEvents*>(this);
        } else if (iid == __uuidof(IAudioEndpointVolumeCallback)) {
            *object = static_cast<IAudioEndpointVolumeCallback*>(this);
        } else {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refCount_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG count = InterlockedDecrement(&refCount_);
        if (count == 0) {
            delete this;
            return 0;
        }
        if (count < 0) {
            logError("audio notification client reference count underflow");
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole,
                                                     LPCWSTR) override {
        notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
        LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnSessionCreated(
        IAudioSessionControl*) override {
        // Registration is refreshed on the UI thread. Registering here
        // would race with the global registration lists.
        notify();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL,
                                                    LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD,
                                                     LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override {
        notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(
        AudioSessionDisconnectReason) override {
        notify();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnNotify(
        PAUDIO_VOLUME_NOTIFICATION_DATA) override {
        // Volume changes must not refresh registrations: unregistering and
        // re-registering the volume callback can itself produce another
        // notification, creating a registration loop.
        notifyVolume();
        return S_OK;
    }

private:
    HWND window_;
    UINT message_;
    UINT volumeMessage_;
    LONG refCount_ = 1;
};

AudioNotificationClient* g_notificationClient = nullptr;
ComPtr<IMMDeviceEnumerator> g_notificationEnumerator;
std::vector<ComPtr<IAudioSessionManager2>> g_sessionManagers;
std::vector<ComPtr<IAudioSessionControl>> g_sessionControls;
ComPtr<IAudioEndpointVolume> g_endpointVolume;

void clearAudioNotificationRegistrations() {
    if (g_endpointVolume && g_notificationClient) {
        const HRESULT result = g_endpointVolume->UnregisterControlChangeNotify(
            g_notificationClient);
        if (FAILED(result)) {
            logHResult("UnregisterControlChangeNotify", result);
        }
    }
    g_endpointVolume.reset();

    if (g_notificationClient) {
        for (auto& control : g_sessionControls) {
            if (control) {
                const HRESULT result =
                    control->UnregisterAudioSessionNotification(
                        g_notificationClient);
                if (FAILED(result)) {
                    logHResult("UnregisterAudioSessionNotification", result);
                }
            }
        }
        for (auto& manager : g_sessionManagers) {
            if (manager) {
                const HRESULT result =
                    manager->UnregisterSessionNotification(
                        g_notificationClient);
                if (FAILED(result)) {
                    logHResult("UnregisterSessionNotification", result);
                }
            }
        }
    }
    g_sessionControls.clear();
    g_sessionManagers.clear();
}

}  // namespace

bool startAudioNotifications(HWND window, UINT message, UINT volumeMessage) {
    stopAudioNotifications();
    if (!window || !IsWindow(window)) {
        logError("cannot start audio notifications without a valid window");
        return false;
    }
    g_notificationClient =
        new AudioNotificationClient(window, message, volumeMessage);
    g_notificationEnumerator = deviceEnumerator();
    if (!g_notificationEnumerator) {
        stopAudioNotifications();
        return false;
    }
    const HRESULT result =
        g_notificationEnumerator->RegisterEndpointNotificationCallback(
            g_notificationClient);
    if (FAILED(result)) {
        logHResult("RegisterEndpointNotificationCallback", result);
        stopAudioNotifications();
        return false;
    }
    return refreshAudioNotifications();
}

bool refreshAudioNotifications() {
    if (!g_notificationClient || !g_notificationEnumerator) {
        logWarning("audio notifications are not started");
        return false;
    }
    clearAudioNotificationRegistrations();
    bool ok = true;

    ComPtr<IMMDeviceCollection> collection;
    const HRESULT enumResult = g_notificationEnumerator->EnumAudioEndpoints(
        eRender, DEVICE_STATE_ACTIVE, collection.put());
    if (FAILED(enumResult) || !collection) {
        logHResult("EnumAudioEndpoints for audio notifications", enumResult);
        ok = false;
    } else {
        UINT deviceCount = 0;
        const HRESULT countResult = collection->GetCount(&deviceCount);
        if (FAILED(countResult)) {
            logHResult("IMMDeviceCollection::GetCount for notifications",
                       countResult);
            ok = false;
        } else {
            for (UINT i = 0; i < deviceCount; ++i) {
                ComPtr<IMMDevice> device;
                const HRESULT itemResult = collection->Item(i, device.put());
                if (FAILED(itemResult) || !device) {
                    logHResult("IMMDeviceCollection::Item for notifications",
                               itemResult);
                    ok = false;
                    continue;
                }
                ComPtr<IAudioSessionManager2> manager;
                const HRESULT managerResult = device->Activate(
                    __uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(manager.put()));
                if (FAILED(managerResult) || !manager) {
                    logHResult(
                        "IMMDevice::Activate(IAudioSessionManager2) for "
                        "notifications",
                        managerResult);
                    ok = false;
                    continue;
                }
                const HRESULT registerResult =
                    manager->RegisterSessionNotification(
                        g_notificationClient);
                if (FAILED(registerResult)) {
                    logHResult("RegisterSessionNotification", registerResult);
                    ok = false;
                }

                ComPtr<IAudioSessionEnumerator> sessions;
                const HRESULT sessionsResult =
                    manager->GetSessionEnumerator(sessions.put());
                if (FAILED(sessionsResult) || !sessions) {
                    logHResult("GetSessionEnumerator for notifications",
                               sessionsResult);
                    ok = false;
                } else {
                    int sessionCount = 0;
                    const HRESULT sessionCountResult =
                        sessions->GetCount(&sessionCount);
                    if (FAILED(sessionCountResult) || sessionCount < 0) {
                        logHResult("IAudioSessionEnumerator::GetCount for "
                                   "notifications",
                                   sessionCountResult);
                        ok = false;
                    } else {
                        for (int j = 0; j < sessionCount; ++j) {
                            ComPtr<IAudioSessionControl> control;
                            const HRESULT sessionResult =
                                sessions->GetSession(j, control.put());
                            if (FAILED(sessionResult) || !control) {
                                logHResult("IAudioSessionEnumerator::"
                                           "GetSession for notifications",
                                           sessionResult);
                                ok = false;
                                continue;
                            }
                            const HRESULT controlRegisterResult =
                                control->RegisterAudioSessionNotification(
                                    g_notificationClient);
                            if (FAILED(controlRegisterResult)) {
                                logHResult(
                                    "RegisterAudioSessionNotification",
                                    controlRegisterResult);
                                ok = false;
                            }
                            g_sessionControls.push_back(
                                ComPtr<IAudioSessionControl>(
                                    control.detach()));
                        }
                    }
                }
                g_sessionManagers.push_back(
                    ComPtr<IAudioSessionManager2>(manager.detach()));
            }
        }
    }

    auto device = defaultDevice(eConsole);
    if (!device) {
        ok = false;
    } else {
        ComPtr<IAudioEndpointVolume> volume;
        if (!activateEndpointVolume(device.get(), volume)) {
            ok = false;
        } else {
            const HRESULT result =
                volume->RegisterControlChangeNotify(g_notificationClient);
            if (FAILED(result)) {
                logHResult("RegisterControlChangeNotify", result);
                ok = false;
            }
            g_endpointVolume.attach(volume.detach());
        }
    }
    return ok;
}

void stopAudioNotifications() {
    clearAudioNotificationRegistrations();
    if (g_notificationEnumerator && g_notificationClient) {
        const HRESULT result =
            g_notificationEnumerator->UnregisterEndpointNotificationCallback(
                g_notificationClient);
        if (FAILED(result)) {
            logHResult("UnregisterEndpointNotificationCallback", result);
        }
    }
    g_notificationEnumerator.reset();
    if (g_notificationClient) {
        g_notificationClient->Release();
        g_notificationClient = nullptr;
    }
}

}  // namespace dar
