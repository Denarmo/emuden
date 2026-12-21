// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/audio_capture_win.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <opus.h>
#include <propsys.h>
#include <wrl/client.h>

#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#define DEN_HAVE_PROCESS_LOOPBACK 1
#else
#define DEN_HAVE_PROCESS_LOOPBACK 0
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/host/parent_lan_bridge_win.h"

namespace den::host {

using Microsoft::WRL::ComPtr;

namespace {

// Windows 10/11 undocumented IPolicyConfig (vtable slot 13 = SetDefaultEndpoint).
constexpr CLSID kPolicyConfigClsid = {
    0x870af99cu, 0x171du, 0x4f9eu, {0xafu, 0x0du, 0xe6u, 0x3du, 0xf4u, 0x0cu, 0x2bu, 0xc9u}};
constexpr IID kPolicyConfigIid = {
    0xf8679f50u, 0x850au, 0x41cfu, {0x9cu, 0x72u, 0x43u, 0x0fu, 0x29u, 0x02u, 0x90u, 0xc8u}};

// PKEY_Device_FriendlyName without relying on INITGUID.
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254eu, 0xdf1cu, 0x4efdu, {0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u}}, 14u};

struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, INT, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, INT, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

struct ComInitScope {
    HRESULT hr = E_FAIL;
    ComInitScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComInitScope() {
        if (hr == S_OK || hr == S_FALSE) {
            CoUninitialize();
        }
    }
};

std::string WideToUtf8(const wchar_t* s) {
    if (!s || !*s) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string DeviceIdOf(IMMDevice* dev) {
    if (!dev) {
        return {};
    }
    LPWSTR raw = nullptr;
    if (FAILED(dev->GetId(&raw)) || !raw) {
        return {};
    }
    std::string out = WideToUtf8(raw);
    CoTaskMemFree(raw);
    return out;
}

std::string DefaultRenderEndpointId(IMMDeviceEnumerator* enumerator, ERole role) {
    ComPtr<IMMDevice> dev;
    if (!enumerator || FAILED(enumerator->GetDefaultAudioEndpoint(eRender, role, &dev))) {
        return {};
    }
    return DeviceIdOf(dev.Get());
}

std::vector<AudioEndpointInfo> ListActiveRenderEndpoints(IMMDeviceEnumerator* enumerator) {
    std::vector<AudioEndpointInfo> out;
    ComPtr<IMMDeviceCollection> col;
    if (!enumerator || FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        return out;
    }
    UINT count = 0;
    if (FAILED(col->GetCount(&count))) {
        return out;
    }
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, &dev)) || !dev) {
            continue;
        }
        AudioEndpointInfo info;
        info.id = DeviceIdOf(dev.Get());
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                info.friendly_name = WideToUtf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
        }
        if (!info.id.empty()) {
            out.push_back(std::move(info));
        }
    }
    return out;
}

bool GetEndpointMuted(IMMDeviceEnumerator* enumerator, std::string_view device_id, bool& out_muted) {
    if (!enumerator || device_id.empty()) {
        return false;
    }
    const std::wstring wid = Utf8ToWide(device_id);
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioEndpointVolume> vol;
    BOOL muted = FALSE;
    if (FAILED(enumerator->GetDevice(wid.c_str(), &dev)) || !dev ||
        FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(vol.GetAddressOf()))) ||
        !vol || FAILED(vol->GetMute(&muted))) {
        return false;
    }
    out_muted = (muted != FALSE);
    return true;
}

bool SetEndpointMuted(IMMDeviceEnumerator* enumerator, std::string_view device_id, bool mute) {
    if (!enumerator || device_id.empty()) {
        return false;
    }
    const std::wstring wid = Utf8ToWide(device_id);
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioEndpointVolume> vol;
    if (FAILED(enumerator->GetDevice(wid.c_str(), &dev)) || !dev ||
        FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(vol.GetAddressOf()))) ||
        !vol) {
        return false;
    }
    return SUCCEEDED(vol->SetMute(mute ? TRUE : FALSE, nullptr));
}

bool SetDefaultRenderEndpoint(IPolicyConfig* policy, std::string_view device_id, ERole role) {
    if (!policy || device_id.empty()) {
        return false;
    }
    const std::wstring wid = Utf8ToWide(device_id);
    return SUCCEEDED(policy->SetDefaultEndpoint(wid.c_str(), role));
}

#if DEN_HAVE_PROCESS_LOOPBACK
class ProcessLoopbackCompletion final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    ProcessLoopbackCompletion() : done_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ProcessLoopbackCompletion() {
        if (done_event_) {
            CloseHandle(done_event_);
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler) ||
            riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        if (done_event_) {
            SetEvent(done_event_);
        }
        return S_OK;
    }

    bool Wait(DWORD timeout_ms) const {
        return done_event_ && WaitForSingleObject(done_event_, timeout_ms) == WAIT_OBJECT_0;
    }

private:
    std::atomic<long> ref_{1};
    HANDLE done_event_ = nullptr;
};

bool StartProcessLoopbackClient(ComPtr<IAudioClient>& out_client,
                                ComPtr<IAudioCaptureClient>& out_capture) {
    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
    ap.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();

    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);

    auto* raw_handler = new ProcessLoopbackCompletion();
    ComPtr<ProcessLoopbackCompletion> handler;
    handler.Attach(raw_handler);
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                             __uuidof(IAudioClient), &pv, handler.Get(), &op);
    if (FAILED(hr) || !op || !handler->Wait(3000)) {
        return false;
    }
    HRESULT activate_hr = E_FAIL;
    ComPtr<IUnknown> unk;
    if (FAILED(op->GetActivateResult(&activate_hr, &unk)) || FAILED(activate_hr) || !unk) {
        return false;
    }
    ComPtr<IAudioClient> client;
    if (FAILED(unk.As(&client)) || !client) {
        return false;
    }

    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 48000;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = static_cast<WORD>((wf.nChannels * wf.wBitsPerSample) / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200000, 0, &wf, nullptr);
    if (FAILED(hr)) {
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                200000, 0, &wf, nullptr);
    }
    if (FAILED(hr)) {
        return false;
    }
    ComPtr<IAudioCaptureClient> capture;
    if (FAILED(client->GetService(IID_PPV_ARGS(&capture))) || !capture || FAILED(client->Start())) {
        return false;
    }
    out_client = std::move(client);
    out_capture = std::move(capture);
    return true;
}
#endif

void WriteBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

void WriteBe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

} // namespace

int SelectVirtualAudioSinkIndex(const std::vector<AudioEndpointInfo>& endpoints) {
    int best_idx = -1;
    int best_score = 0;
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
        if (endpoints[i].id.empty()) {
            continue;
        }
        const std::string low = ToLower(endpoints[i].friendly_name);
        if (low.find("microphone") != std::string::npos) {
            continue;
        }
        int score = 0;
        if (low.find("steam streaming speakers") != std::string::npos) {
            score = 100;
        } else if (low.find("cable input") != std::string::npos ||
                   low.find("vb-audio") != std::string::npos ||
                   low.find("hi-fi cable") != std::string::npos) {
            score = 90;
        } else if (low.find("voicemeeter input") != std::string::npos ||
                   low.find("steelseries sonar") != std::string::npos ||
                   low.find("virtual audio") != std::string::npos ||
                   low.find("sudomaker") != std::string::npos) {
            score = 70;
        }
        if (score > best_score) {
            best_score = score;
            best_idx = static_cast<int>(i);
        }
    }
    return best_idx;
}

HostAudioSilencer::HostAudioSilencer(std::filesystem::path backup_path)
    : backup_path_(std::move(backup_path)) {}

HostAudioSilencer::~HostAudioSilencer() {
    RestoreLocalPlayback();
}

void HostAudioSilencer::ClearStateLocked() {
    has_pending_restore_ = false;
    saved_console_.clear();
    saved_multimedia_.clear();
    saved_comms_.clear();
    saved_mutes_.clear();
    active_mode_ = "none";
}

bool HostAudioSilencer::SaveBackupLocked() const {
    if (backup_path_.empty()) {
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(backup_path_.parent_path(), ec);
    JsonValue mutes_arr;
    mutes_arr.kind = JsonValue::Kind::Array;
    for (const SavedMute& m : saved_mutes_) {
        mutes_arr.items.push_back(JsonObject({
            {"id", JsonString(m.id)},
            {"was_muted", JsonBool(m.was_muted)},
        }));
    }
    const JsonValue root = JsonObject({
        {"default_console", JsonString(saved_console_)},
        {"default_multimedia", JsonString(saved_multimedia_)},
        {"default_communications", JsonString(saved_comms_)},
        {"muted_endpoints", std::move(mutes_arr)},
    });
    return WriteFileAtomic(backup_path_, WriteJson(root) + "\n");
}

void HostAudioSilencer::RestoreLocked(const std::string& def_console,
                                      const std::string& def_multimedia,
                                      const std::string& def_comms,
                                      const std::vector<SavedMute>& mutes) {
    ComInitScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IPolicyConfig> policy;
    if (!def_console.empty() || !def_multimedia.empty() || !def_comms.empty()) {
        if (SUCCEEDED(CoCreateInstance(kPolicyConfigClsid, nullptr, CLSCTX_ALL, kPolicyConfigIid,
                                       reinterpret_cast<void**>(policy.GetAddressOf()))) &&
            policy) {
            if (!def_console.empty()) (void)SetDefaultRenderEndpoint(policy.Get(), def_console, eConsole);
            if (!def_multimedia.empty()) (void)SetDefaultRenderEndpoint(policy.Get(), def_multimedia, eMultimedia);
            if (!def_comms.empty()) (void)SetDefaultRenderEndpoint(policy.Get(), def_comms, eCommunications);
        } else {
            log::Warn("host", "Could not create IPolicyConfig to restore default audio endpoints.");
        }
    }
    if (!mutes.empty() &&
        SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   IID_PPV_ARGS(&enumerator))) &&
        enumerator) {
        for (const SavedMute& m : mutes) {
            (void)SetEndpointMuted(enumerator.Get(), m.id, m.was_muted);
        }
    }
}

void HostAudioSilencer::RecoverStaleBackupIfNeeded() {
    std::lock_guard lock(mutex_);
    if (backup_path_.empty()) {
        return;
    }
    const auto text = ReadTextFile(backup_path_);
    if (!text) {
        return;
    }
    if (const auto parsed = ParseJson(*text); parsed && parsed->kind == JsonValue::Kind::Object) {
        const std::string def_c = parsed->String("default_console");
        const std::string def_m = parsed->String("default_multimedia");
        const std::string def_comm = parsed->String("default_communications");
        std::vector<SavedMute> mutes;
        if (const JsonValue* arr = parsed->Find("muted_endpoints"); arr && arr->kind == JsonValue::Kind::Array) {
            for (const JsonValue& item : arr->items) {
                if (item.kind == JsonValue::Kind::Object) {
                    const std::string id = item.String("id");
                    const JsonValue* wm = item.Find("was_muted");
                    if (!id.empty() && wm && wm->kind == JsonValue::Kind::Bool) {
                        mutes.push_back({id, wm->boolean});
                    }
                }
            }
        }
        if (!def_c.empty() || !def_m.empty() || !def_comm.empty() || !mutes.empty()) {
            log::Info("host", "Recovering host audio settings from stale backup.");
            RestoreLocked(def_c, def_m, def_comm, mutes);
        }
    }
    std::error_code ec;
    std::filesystem::remove(backup_path_, ec);
}

std::optional<std::string> HostAudioSilencer::ActivateVirtualSink() {
    std::lock_guard lock(mutex_);
    if (has_pending_restore_) {
        RestoreLocked(saved_console_, saved_multimedia_, saved_comms_, saved_mutes_);
        if (!backup_path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(backup_path_, ec);
        }
        ClearStateLocked();
    }

    ComInitScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return std::nullopt;
    }

    const std::vector<AudioEndpointInfo> endpoints = ListActiveRenderEndpoints(enumerator.Get());
    const int sink_idx = SelectVirtualAudioSinkIndex(endpoints);
    if (sink_idx < 0) {
        return std::nullopt;
    }
    const AudioEndpointInfo& sink = endpoints[static_cast<std::size_t>(sink_idx)];

    const std::string cur_c = DefaultRenderEndpointId(enumerator.Get(), eConsole);
    const std::string cur_m = DefaultRenderEndpointId(enumerator.Get(), eMultimedia);
    const std::string cur_comm = DefaultRenderEndpointId(enumerator.Get(), eCommunications);
    bool was_sink_muted = false;
    const bool have_sink_mute = GetEndpointMuted(enumerator.Get(), sink.id, was_sink_muted);
    const bool need_switch = (cur_c != sink.id || cur_m != sink.id || cur_comm != sink.id);
    const bool need_unmute = have_sink_mute && was_sink_muted;

    if (need_switch || need_unmute) {
        saved_console_ = (cur_c != sink.id) ? cur_c : std::string{};
        saved_multimedia_ = (cur_m != sink.id) ? cur_m : std::string{};
        saved_comms_ = (cur_comm != sink.id) ? cur_comm : std::string{};
        saved_mutes_.clear();
        if (need_unmute) {
            saved_mutes_.push_back({sink.id, true});
        }
        if (!SaveBackupLocked()) {
            log::Warn("host", "Could not persist audio_backup.json before switching audio sink.");
        }

        bool switched_any = false;
        if (need_switch) {
            ComPtr<IPolicyConfig> policy;
            if (SUCCEEDED(CoCreateInstance(kPolicyConfigClsid, nullptr, CLSCTX_ALL, kPolicyConfigIid,
                                           reinterpret_cast<void**>(policy.GetAddressOf()))) &&
                policy) {
                switched_any |= SetDefaultRenderEndpoint(policy.Get(), sink.id, eConsole);
                switched_any |= SetDefaultRenderEndpoint(policy.Get(), sink.id, eMultimedia);
                switched_any |= SetDefaultRenderEndpoint(policy.Get(), sink.id, eCommunications);
            }
            if (!switched_any) {
                log::Warn("host", "Failed switching default audio output to '{}'; falling back to process loopback.",
                          sink.friendly_name);
                if (!backup_path_.empty()) {
                    std::error_code ec;
                    std::filesystem::remove(backup_path_, ec);
                }
                ClearStateLocked();
                return std::nullopt;
            }
        }
        if (need_unmute) {
            (void)SetEndpointMuted(enumerator.Get(), sink.id, false);
        }
        has_pending_restore_ = true;
    }

    active_mode_ = "virtual_sink";
    log::Info("host", "Host audio routed silently to virtual sink '{}' for streaming.", sink.friendly_name);
    return sink.id;
}

bool HostAudioSilencer::MuteActiveDefaultEndpoints() {
    std::lock_guard lock(mutex_);
    ComInitScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return false;
    }

    std::vector<std::string> targets;
    for (ERole role : {eConsole, eMultimedia, eCommunications}) {
        const std::string id = DefaultRenderEndpointId(enumerator.Get(), role);
        if (!id.empty() && std::find(targets.begin(), targets.end(), id) == targets.end()) {
            targets.push_back(id);
        }
    }
    if (targets.empty()) {
        return false;
    }

    std::vector<SavedMute> mutes;
    for (const std::string& id : targets) {
        bool was_muted = false;
        if (GetEndpointMuted(enumerator.Get(), id, was_muted)) {
            mutes.push_back({id, was_muted});
        }
    }
    if (mutes.empty()) {
        return false;
    }

    saved_console_.clear();
    saved_multimedia_.clear();
    saved_comms_.clear();
    saved_mutes_ = mutes;
    (void)SaveBackupLocked();

    bool any_ok = false;
    for (const SavedMute& m : mutes) {
        if (m.was_muted) {
            any_ok = true;
            continue;
        }
        any_ok |= SetEndpointMuted(enumerator.Get(), m.id, true);
    }
    if (!any_ok) {
        if (!backup_path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(backup_path_, ec);
        }
        ClearStateLocked();
        return false;
    }

    has_pending_restore_ = true;
    active_mode_ = "process_loopback";
    log::Info("host", "Host speakers muted during streaming (capturing pre-mute process loopback audio).");
    return true;
}

void HostAudioSilencer::RestoreLocalPlayback() {
    std::lock_guard lock(mutex_);
    if (!has_pending_restore_ && active_mode_ == "none") {
        return;
    }
    const std::string mode = active_mode_;
    if (has_pending_restore_) {
        RestoreLocked(saved_console_, saved_multimedia_, saved_comms_, saved_mutes_);
        if (!backup_path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(backup_path_, ec);
        }
        log::Info("host", "Restored host audio output (was '{}').", mode);
    }
    ClearStateLocked();
}

std::string HostAudioSilencer::ActiveMode() const {
    std::lock_guard lock(mutex_);
    return active_mode_;
}

bool HostAudioSilencer::IsLocalAudioMuted() const {
    std::lock_guard lock(mutex_);
    return active_mode_ == "virtual_sink" || active_mode_ == "process_loopback";
}

struct AudioCapturePipeline::Impl {
    AudioStreamParams params;
    SOCKET udp_sock = INVALID_SOCKET;
    std::atomic<bool> stop{false};

    std::mutex endpoint_mutex;
    sockaddr_in client_addr{};
    bool has_client_addr = false;
    bool punch_pending = false;
    std::chrono::steady_clock::time_point punch_deadline{};
    std::chrono::steady_clock::time_point last_punch_sent{};
    std::string external_ip;

    std::thread ping_thread;
    std::thread audio_thread;

    ~Impl() {
        StopAll();
    }

    void StopAll() {
        stop.store(true);
        if (udp_sock != INVALID_SOCKET) {
            closesocket(udp_sock);
            udp_sock = INVALID_SOCKET;
        }
        if (ping_thread.joinable()) {
            ping_thread.join();
        }
        if (audio_thread.joinable()) {
            audio_thread.join();
        }
    }

    void RunPingThread() {
        static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
        std::array<char, 256> buf{};
        while (!stop.load()) {
            {
                sockaddr_in target{};
                bool do_punch = false;
                const auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard lock(endpoint_mutex);
                    if (punch_pending && has_client_addr && now < punch_deadline &&
                        now - last_punch_sent >= std::chrono::milliseconds(90)) {
                        target = client_addr;
                        last_punch_sent = now;
                        do_punch = true;
                    }
                }
                if (do_punch && udp_sock != INVALID_SOCKET) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&target), sizeof(target));
                }
            }

            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(udp_sock, &fds);
            timeval tv{0, 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                continue;
            }
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(udp_sock, buf.data(), static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n > 0) {
                const bool is_punch =
                    (n == static_cast<int>(sizeof(kPunch) - 1) && std::memcmp(buf.data(), kPunch, sizeof(kPunch) - 1) == 0);
                {
                    std::lock_guard lock(endpoint_mutex);
                    client_addr = from;
                    has_client_addr = true;
                    if (!is_punch) {
                        punch_pending = false;
                    }
                }
                if (is_punch) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&from), flen);
                }
            }
        }
    }

    void RunAudioLoop() {
        DWORD task_idx = 0;
        HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        int opus_err = 0;
        OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &opus_err);
        if (!enc || opus_err != OPUS_OK) {
            log::Error("host", "opus_encoder_create failed.");
            if (avrt) AvRevertMmThreadCharacteristics(avrt);
            if (com_hr == S_OK || com_hr == S_FALSE) CoUninitialize();
            return;
        }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(std::clamp(params.bitrate_bps, 64000, 256000)));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> capture;

        bool wasapi_ok = false;
        bool using_process_loopback = false;
        WAVEFORMATEX* mix = nullptr;
#if DEN_HAVE_PROCESS_LOOPBACK
        if (params.use_process_loopback) {
            if (StartProcessLoopbackClient(client, capture)) {
                wasapi_ok = true;
                using_process_loopback = true;
                if (params.on_process_loopback_started) {
                    params.on_process_loopback_started();
                }
            } else {
                log::Warn("host", "Process loopback unavailable; falling back to default endpoint loopback without muting host speakers.");
            }
        }
#endif
        if (!wasapi_ok &&
            SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            HRESULT dev_hr = E_FAIL;
            if (!params.capture_device_id.empty()) {
                const std::wstring wid = Utf8ToWide(params.capture_device_id);
                dev_hr = enumerator->GetDevice(wid.c_str(), &device);
            }
            if (FAILED(dev_hr) || !device) {
                dev_hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            }
            if (SUCCEEDED(dev_hr) && device &&
                SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(client.GetAddressOf()))) &&
                SUCCEEDED(client->GetMixFormat(&mix)) && mix != nullptr) {
                if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                                 200000, 0, mix, nullptr)) &&
                    SUCCEEDED(client->GetService(IID_PPV_ARGS(&capture))) &&
                    SUCCEEDED(client->Start())) {
                    wasapi_ok = true;
                }
            }
        }

        constexpr int kFrameSamples = 240; // 5 ms at 48 kHz
        std::vector<float> fifo;
        fifo.reserve(4096 * 2);
        std::array<std::uint8_t, 12 + 512> rtp_pkt{};
        std::uint16_t seq = 1;
        std::uint32_t ts = 0;

        auto send_silence_or_fifo = [&] {
            sockaddr_in dst{};
            bool has_dst = false;
            {
                std::lock_guard lock(endpoint_mutex);
                dst = client_addr;
                has_dst = has_client_addr;
            }
            if (!has_dst) {
                return;
            }
            while (fifo.size() >= static_cast<std::size_t>(kFrameSamples * 2)) {
                const int enc_len = opus_encode_float(
                    enc, fifo.data(), kFrameSamples, rtp_pkt.data() + 12, static_cast<opus_int32>(rtp_pkt.size() - 12));
                fifo.erase(fifo.begin(), fifo.begin() + (kFrameSamples * 2));
                if (enc_len > 0) {
                    rtp_pkt[0] = 0x80u;
                    rtp_pkt[1] = 97u; // Opus payload type
                    WriteBe16(rtp_pkt.data() + 2, seq++);
                    WriteBe32(rtp_pkt.data() + 4, ts);
                    WriteBe32(rtp_pkt.data() + 8, 0x454D5541u);
                    ts += kFrameSamples;
                    sendto(udp_sock, reinterpret_cast<const char*>(rtp_pkt.data()), 12 + enc_len, 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
            }
        };

        const std::uint32_t src_rate = using_process_loopback ? 48000u : (mix && mix->nSamplesPerSec > 0 ? mix->nSamplesPerSec : 48000u);
        const std::uint16_t src_ch = using_process_loopback ? 2u : (mix && mix->nChannels > 0 ? mix->nChannels : 2u);
        const bool is_float =
            !using_process_loopback && mix &&
            (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
             (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->wBitsPerSample == 32));

        while (!stop.load()) {
            if (!wasapi_ok) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                fifo.insert(fifo.end(), static_cast<std::size_t>(kFrameSamples * 2), 0.0f);
                send_silence_or_fifo();
                continue;
            }

            UINT32 pkt_len = 0;
            bool got_any = false;
            while (!stop.load() && SUCCEEDED(capture->GetNextPacketSize(&pkt_len)) && pkt_len > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    break;
                }
                got_any = true;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                    const std::size_t out_frames =
                        src_rate == 48000 ? frames : static_cast<std::size_t>((frames * 48000ULL) / src_rate);
                    fifo.insert(fifo.end(), out_frames * 2, 0.0f);
                } else {
                    const auto sample_at = [&](UINT32 f, UINT16 ch) -> float {
                        const std::size_t c = std::min<std::size_t>(ch, src_ch - 1);
                        if (is_float) {
                            const auto* fp = reinterpret_cast<const float*>(data);
                            return std::clamp(fp[static_cast<std::size_t>(f) * src_ch + c], -1.0f, 1.0f);
                        }
                        const auto* ip = reinterpret_cast<const std::int16_t*>(data);
                        return static_cast<float>(ip[static_cast<std::size_t>(f) * src_ch + c]) / 32768.0f;
                    };
                    if (src_rate == 48000) {
                        for (UINT32 f = 0; f < frames; ++f) {
                            fifo.push_back(sample_at(f, 0));
                            fifo.push_back(src_ch >= 2 ? sample_at(f, 1) : sample_at(f, 0));
                        }
                    } else {
                        const double step = static_cast<double>(src_rate) / 48000.0;
                        for (double pos = 0.0; static_cast<UINT32>(pos) < frames; pos += step) {
                            const UINT32 idx = static_cast<UINT32>(pos);
                            fifo.push_back(sample_at(idx, 0));
                            fifo.push_back(src_ch >= 2 ? sample_at(idx, 1) : sample_at(idx, 0));
                        }
                    }
                }
                capture->ReleaseBuffer(frames);
                send_silence_or_fifo();
            }

            if (!got_any) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }

        if (client) {
            client->Stop();
        }
        if (mix) {
            CoTaskMemFree(mix);
        }
        opus_encoder_destroy(enc);
        if (avrt) {
            AvRevertMmThreadCharacteristics(avrt);
        }
        if (com_hr == S_OK || com_hr == S_FALSE) {
            CoUninitialize();
        }
    }
};

AudioCapturePipeline::AudioCapturePipeline() = default;

AudioCapturePipeline::~AudioCapturePipeline() {
    Stop();
}

Status AudioCapturePipeline::ReservePort(std::uint16_t bind_port, std::string_view client_ip, bool probe_stun) {
    Stop();
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    auto impl = std::make_unique<Impl>();
    impl->params.audio_bind_port = bind_port;
    impl->params.client_ip = std::string(client_ip);

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return Status::Fail("Failed creating UDP socket for audio stream.");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(bind_port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return Status::Fail("Failed binding UDP audio stream socket.");
    }
    sockaddr_in bound{};
    int len = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_.store(ntohs(bound.sin_port));
    }

    if (probe_stun) {
        if (auto stun = ProbeStunOnWinSocket(static_cast<std::uintptr_t>(s), 350); stun && stun->ok) {
            impl->external_ip = stun->mapped.ip_string;
            external_port_.store(stun->mapped.port);
        }
    }

    impl->udp_sock = s;
    impl_ = std::move(impl);
    running_.store(false);
    impl_->ping_thread = std::thread(&Impl::RunPingThread, impl_.get());
    return {};
}

Status AudioCapturePipeline::Start(const AudioStreamParams& params) {
    if (impl_ && impl_->udp_sock != INVALID_SOCKET && !running_.load()) {
        impl_->params = params;
        running_.store(true);
        impl_->audio_thread = std::thread(&Impl::RunAudioLoop, impl_.get());
        return {};
    }

    const Status st = ReservePort(params.audio_bind_port, params.client_ip);
    if (!st.ok) {
        return st;
    }
    impl_->params = params;
    running_.store(true);
    impl_->audio_thread = std::thread(&Impl::RunAudioLoop, impl_.get());
    return {};
}

void AudioCapturePipeline::Stop() {
    if (!impl_) {
        return;
    }
    impl_->StopAll();
    impl_.reset();
    running_.store(false);
    bound_port_.store(0);
    external_port_.store(0);
}

std::string AudioCapturePipeline::ExternalIp() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->endpoint_mutex);
    return impl_->external_ip;
}

void AudioCapturePipeline::SetClientEndpoint(std::string_view ip, std::uint16_t port) {
    if (!impl_ || ip.empty() || port == 0 || impl_->udp_sock == INVALID_SOCKET) {
        return;
    }
    sockaddr_in ca{};
    ca.sin_family = AF_INET;
    ca.sin_port = htons(port);
    const std::string ip_s(ip);
    if (inet_pton(AF_INET, ip_s.c_str(), &ca.sin_addr) == 1) {
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(impl_->endpoint_mutex);
            impl_->client_addr = ca;
            impl_->has_client_addr = true;
            impl_->punch_pending = true;
            impl_->punch_deadline = now + std::chrono::seconds(5);
            impl_->last_punch_sent = now;
        }
        static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
        sendto(impl_->udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
               reinterpret_cast<const sockaddr*>(&ca), sizeof(ca));
    }
}

} // namespace den::host
