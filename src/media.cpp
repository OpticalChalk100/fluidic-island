#include "media.hpp"
#include "extras.hpp"
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>
#include <array>
#include <roapi.h>
#include <winstring.h>
#include <cstring>

namespace {

constexpr GUID IID_IAsyncInfo = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID IID_IGSMTCManagerStatics = {0x2050c4ee, 0x11a0, 0x57de, {0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45}};
constexpr GUID IID_IRandomAccessStream = {0x905a0fe1, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
constexpr GUID IID_IInputStream = {0x905a0fe2, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
constexpr GUID IID_IBufferFactory = {0x71af914d, 0xc10f, 0x484b, {0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27}};
constexpr GUID IID_IBufferByteAccess = {0x905a0fef, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};

constexpr CLSID CLSID_PolicyConfigClient_Local = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
constexpr GUID IID_IPolicyConfig_Local = {0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

template <typename Fn>
Fn VtblFn(void* obj, size_t slot) {
    void** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vtbl[slot]);
}

bool AwaitAsync(IInspectable* op, DWORD timeoutMs = 1500) {
    if (!op) return false;
    IUnknown* info = nullptr;
    if (FAILED(op->QueryInterface(IID_IAsyncInfo, reinterpret_cast<void**>(&info))) || !info) return false;
    using GetStatusFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
    auto getStatus = VtblFn<GetStatusFn>(info, 7);
    DWORD waited = 0;
    int status = 0;
    while (waited < timeoutMs) {
        if (FAILED(getStatus(info, &status))) break;
        if (status != 0) break;
        Sleep(2);
        waited += 2;
    }
    info->Release();
    return status == 1;
}

template <typename T>
bool AwaitOpResult(IInspectable* op, T* out) {
    if (!AwaitAsync(op)) return false;
    using GetResultsFn = HRESULT(STDMETHODCALLTYPE*)(void*, T*);
    return SUCCEEDED(VtblFn<GetResultsFn>(op, 8)(op, out));
}

template <typename T>
bool AwaitOpProgressResult(IInspectable* op, T* out) {
    if (!AwaitAsync(op, 2000)) return false;
    using GetResultsFn = HRESULT(STDMETHODCALLTYPE*)(void*, T*);
    return SUCCEEDED(VtblFn<GetResultsFn>(op, 10)(op, out));
}

std::wstring HStringToWide(HSTRING hs) {
    if (!hs) return {};
    UINT32 len = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(hs, &len);
    std::wstring res = raw ? std::wstring(raw, len) : std::wstring();
    WindowsDeleteString(hs);
    return res;
}

class HStr {
public:
    explicit HStr(const wchar_t* s) {
        WindowsCreateString(s, (UINT32)wcslen(s), &h_);
    }
    ~HStr() { if (h_) WindowsDeleteString(h_); }
    HSTRING Get() const { return h_; }
private:
    HSTRING h_ = nullptr;
};

ComPtr<IAudioEndpointVolume> GetEndpointVolume(EDataFlow flow = eRender, ERole role = eMultimedia) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.Put()))))
        return {};
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(flow, role, device.Put()))) {
        if (role != eConsole && FAILED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, device.Put())))
            return {};
    }
    if (!device) return {};
    ComPtr<IAudioEndpointVolume> vol;
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, vol.PutVoid())))
        return {};
    return vol;
}

bool CheckCaptureMicActive() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.Put()))))
        return false;
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, device.Put()))) {
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, device.Put())))
            return false;
    }
    if (!device) return false;
    ComPtr<IAudioSessionManager2> mgr2;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, mgr2.PutVoid())))
        return false;
    ComPtr<IAudioSessionEnumerator> enumSess;
    if (FAILED(mgr2->GetSessionEnumerator(enumSess.Put())) || !enumSess)
        return false;
    int count = 0;
    if (FAILED(enumSess->GetCount(&count))) return false;
    for (int i = 0; i < count; i++) {
        ComPtr<IAudioSessionControl> ctrl;
        if (SUCCEEDED(enumSess->GetSession(i, ctrl.Put())) && ctrl) {
            AudioSessionState st = AudioSessionStateInactive;
            if (SUCCEEDED(ctrl->GetState(&st)) && st == AudioSessionStateActive) {
                return true;
            }
        }
    }
    return false;
}

std::vector<AudioOutputDevice> EnumerateOutputDevices(std::wstring& outActiveId, std::wstring& outActiveName) {
    std::vector<AudioOutputDevice> res;
    outActiveId.clear();
    outActiveName.clear();
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.Put()))))
        return res;

    ComPtr<IMMDevice> defDev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, defDev.Put())) && defDev) {
        LPWSTR defId = nullptr;
        if (SUCCEEDED(defDev->GetId(&defId)) && defId) {
            outActiveId = defId;
            CoTaskMemFree(defId);
        }
    }

    ComPtr<IMMDeviceCollection> col;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.Put())) || !col)
        return res;
    UINT count = 0;
    if (FAILED(col->GetCount(&count))) return res;

    for (UINT i = 0; i < count; i++) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, dev.Put())) || !dev) continue;
        LPWSTR idStr = nullptr;
        if (FAILED(dev->GetId(&idStr)) || !idStr) continue;
        std::wstring devId = idStr;
        CoTaskMemFree(idStr);

        std::wstring friendly = L"Audio Output";
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.Put())) && props) {
            PROPVARIANT pv{};
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                friendly = pv.pwszVal;
            }
            PropVariantClear(&pv);
        }

        // Shorten long "(Realtek(R) Audio)" suffixes for compact chip display while keeping device name clear
        auto paren = friendly.find(L" (");
        std::wstring shortName = (paren != std::wstring::npos && paren >= 4) ? friendly.substr(0, paren) : friendly;
        bool isDef = (!outActiveId.empty() && _wcsicmp(devId.c_str(), outActiveId.c_str()) == 0);
        if (isDef) outActiveName = shortName;
        res.push_back({devId, shortName, isDef});
    }
    return res;
}

std::vector<uint8_t> ReadThumbnailBytes(IInspectable* thumbRef) {
    if (!thumbRef) return {};
    ComPtr<IInspectable> streamOp;
    using OpenReadFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    if (FAILED(VtblFn<OpenReadFn>(thumbRef, 6)(thumbRef, streamOp.Put())) || !streamOp) return {};
    ComPtr<IInspectable> stream;
    if (!AwaitOpResult(streamOp.Get(), stream.Put()) || !stream) return {};

    ComPtr<IInspectable> ras;
    if (FAILED(stream->QueryInterface(IID_IRandomAccessStream, ras.PutVoid())) || !ras)
        return {};

    using GetSizeFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64*);
    UINT64 size64 = 0;
    if (FAILED(VtblFn<GetSizeFn>(ras.Get(), 6)(ras.Get(), &size64)) || size64 == 0 || size64 > 4 * 1024 * 1024)
        return {};

    ComPtr<IInspectable> inputStream;
    if (FAILED(stream->QueryInterface(IID_IInputStream, inputStream.PutVoid())) || !inputStream)
        return {};

    HStr bufClass(L"Windows.Storage.Streams.Buffer");
    ComPtr<IInspectable> bufFactory;
    if (FAILED(RoGetActivationFactory(bufClass.Get(), IID_IBufferFactory, bufFactory.PutVoid())) || !bufFactory)
        return {};

    ComPtr<IInspectable> buffer;
    using CreateBufFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, IInspectable**);
    if (FAILED(VtblFn<CreateBufFn>(bufFactory.Get(), 6)(bufFactory.Get(), (UINT32)size64, buffer.Put())) || !buffer)
        return {};

    ComPtr<IInspectable> readOp;
    using ReadAsyncFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable*, UINT32, UINT32, IInspectable**);
    if (FAILED(VtblFn<ReadAsyncFn>(inputStream.Get(), 6)(inputStream.Get(), buffer.Get(), (UINT32)size64, 0, readOp.Put())) || !readOp)
        return {};

    ComPtr<IInspectable> outBuf;
    if (!AwaitOpProgressResult(readOp.Get(), outBuf.Put()) || !outBuf)
        return {};

    using GetLenFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32*);
    UINT32 actualLen = 0;
    VtblFn<GetLenFn>(outBuf.Get(), 7)(outBuf.Get(), &actualLen);
    if (actualLen == 0) return {};

    ComPtr<IUnknown> byteAccess;
    if (FAILED(outBuf->QueryInterface(IID_IBufferByteAccess, byteAccess.PutVoid())) || !byteAccess)
        return {};
    using BufferPtrFn = HRESULT(STDMETHODCALLTYPE*)(void*, uint8_t**);
    uint8_t* ptr = nullptr;
    if (FAILED(VtblFn<BufferPtrFn>(byteAccess.Get(), 3)(byteAccess.Get(), &ptr)) || !ptr)
        return {};

    return std::vector<uint8_t>(ptr, ptr + actualLen);
}

ComPtr<IInspectable> AcquireGsmtcManager() {
    HStr cls(L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager");
    ComPtr<IInspectable> statics;
    if (FAILED(RoGetActivationFactory(cls.Get(), IID_IGSMTCManagerStatics, statics.PutVoid())) || !statics)
        return {};
    ComPtr<IInspectable> op;
    using ReqFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    if (FAILED(VtblFn<ReqFn>(statics.Get(), 6)(statics.Get(), op.Put())) || !op)
        return {};
    ComPtr<IInspectable> mgr;
    if (!AwaitOpResult(op.Get(), mgr.Put()))
        return {};
    return mgr;
}

ComPtr<IInspectable> GetCurrentSession(IInspectable* mgr, bool* outLostMgr = nullptr) {
    if (outLostMgr) *outLostMgr = false;
    if (!mgr) return {};
    ComPtr<IInspectable> defSess;
    using GetCurFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    VtblFn<GetCurFn>(mgr, 6)(mgr, defSess.Put());

    // Prefer an actively playing session (and music apps over paused browser tabs)
    ComPtr<IInspectable> list;
    using GetSessFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    HRESULT hrSess = VtblFn<GetSessFn>(mgr, 7)(mgr, list.Put());
    if (FAILED(hrSess)) {
        if (outLostMgr && (hrSess == RPC_E_DISCONNECTED || hrSess == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE))) {
            *outLostMgr = true;
        }
        return defSess;
    }
    if (!list) return defSess;

    using GetSizeFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32*);
    using GetAtFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, IInspectable**);
    UINT32 count = 0;
    if (FAILED(VtblFn<GetSizeFn>(list.Get(), 7)(list.Get(), &count)) || count == 0) return defSess;

    auto isKnownMusicApp = [](const std::wstring& app) {
        std::wstring low = app;
        for (auto& c : low) c = towlower(c);
        static const wchar_t* kMusic[] = {
            L"spotify", L"applemusic", L"apple.music", L"tidal", L"deezer",
            L"amazonmusic", L"musicbee", L"foobar2000", L"aimp", L"winamp",
            L"qobuz", L"soundcloud", L"youtubemusic", L"ytmdesktop", L"itunes",
            L"cider", L"plexamp", L"dopamine", L"mediamonkey"
        };
        for (const auto* k : kMusic) {
            if (low.find(k) != std::wstring::npos) return true;
        }
        return false;
    };

    ComPtr<IInspectable> best = defSess;
    int bestScore = -1;
    for (UINT32 i = 0; i < count; i++) {
        ComPtr<IInspectable> s;
        if (FAILED(VtblFn<GetAtFn>(list.Get(), 6)(list.Get(), i, s.Put())) || !s) continue;
        int score = 0;
        if (defSess && s.Get() == defSess.Get()) score += 5;

        ComPtr<IInspectable> pInfo;
        using GetPbFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
        if (SUCCEEDED(VtblFn<GetPbFn>(s.Get(), 9)(s.Get(), pInfo.Put())) && pInfo) {
            int pbStatus = 0;
            using GetStatusFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
            if (SUCCEEDED(VtblFn<GetStatusFn>(pInfo.Get(), 7)(pInfo.Get(), &pbStatus)) && pbStatus == 4) {
                score += 100;
            }
        }
        HSTRING appHs = nullptr;
        using GetStrFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING*);
        if (SUCCEEDED(VtblFn<GetStrFn>(s.Get(), 6)(s.Get(), &appHs))) {
            std::wstring app = HStringToWide(appHs);
            if (isKnownMusicApp(app)) score += 10;
        }
        if (score > bestScore) {
            bestScore = score;
            best = s;
        }
    }
    return best;
}

bool ClassifyIsMusic(const std::wstring& appId, int playbackType) {
    if (playbackType == 2 || playbackType == 3) return false; // Explicit Video or Image
    std::wstring low = appId;
    for (auto& c : low) c = towlower(c);

    static const wchar_t* kMusicApps[] = {
        L"spotify", L"applemusic", L"apple.music", L"tidal", L"deezer",
        L"amazonmusic", L"musicbee", L"foobar2000", L"aimp", L"winamp",
        L"qobuz", L"soundcloud", L"youtubemusic", L"ytmdesktop", L"itunes",
        L"cider", L"plexamp", L"dopamine", L"mediamonkey"
    };
    for (const auto* k : kMusicApps) {
        if (low.find(k) != std::wstring::npos) return true;
    }

    static const wchar_t* kVideoOrBrowser[] = {
        L"chrome", L"msedge", L"firefox", L"brave", L"opera", L"vivaldi",
        L"arc", L"zen", L"waterfox", L"vlc", L"mpv", L"mpc-hc", L"mpc-be",
        L"potplayer", L"kmplayer", L"gom", L"zunevideo", L"kodi", L"stremio",
        L"netflix", L"primevideo", L"disney", L"hotstar", L"twitch"
    };
    for (const auto* k : kVideoOrBrowser) {
        if (low.find(k) != std::wstring::npos) return false;
    }

    if (low.find(L"zunemusic") != std::wstring::npos) {
        return playbackType == 1; // Windows Media Player: true only for Audio, not mkv/mp4 series
    }
    return playbackType == 1;
}

} // namespace

MediaController::MediaController() = default;
MediaController::~MediaController() { Stop(); }

void MediaController::Start() {
    if (workerThread_) return;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    cmdWakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    workerThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<MediaController*>(p)->WorkerLoop();
        return 0;
    }, this, 0, nullptr);
    cmdThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<MediaController*>(p)->CmdLoop();
        return 0;
    }, this, 0, nullptr);
    audioThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<MediaController*>(p)->AudioLoop();
        return 0;
    }, this, 0, nullptr);
}

void MediaController::Stop() {
    if (stopEvent_) SetEvent(stopEvent_);
    if (workerThread_) {
        WaitForSingleObject(workerThread_, 2000);
        CloseHandle(workerThread_);
        workerThread_ = nullptr;
    }
    if (cmdThread_) {
        WaitForSingleObject(cmdThread_, 2000);
        CloseHandle(cmdThread_);
        cmdThread_ = nullptr;
    }
    if (audioThread_) {
        WaitForSingleObject(audioThread_, 2000);
        CloseHandle(audioThread_);
        audioThread_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    if (cmdWakeEvent_) {
        CloseHandle(cmdWakeEvent_);
        cmdWakeEvent_ = nullptr;
    }
}

MediaInfo MediaController::GetSnapshot() {
    std::lock_guard<std::mutex> lk(mu_);
    return info_;
}

void MediaController::GetSpectrum(std::array<float, 6>& outBands, float& outBeat) {
    std::lock_guard<std::mutex> lk(specMu_);
    outBands = spectrum_;
    outBeat = beatEnergy_;
}

void MediaController::EnqueueCmd(const PendingCmd& c) {
    {
        std::lock_guard<std::mutex> lk(cmdMu_);
        if (c.cmd == 4 && !cmdQueue_.empty() && cmdQueue_.back().cmd == 4) {
            cmdQueue_.back() = c;
        } else {
            cmdQueue_.push_back(c);
        }
    }
    if (cmdWakeEvent_) SetEvent(cmdWakeEvent_);
}

void MediaController::CmdLoop() {
    RoInitialize(RO_INIT_MULTITHREADED);
    ComPtr<IInspectable> mgr = AcquireGsmtcManager();
    HANDLE waits[2] = { stopEvent_, cmdWakeEvent_ };

    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
        for (;;) {
            if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) break;
            PendingCmd c;
            {
                std::lock_guard<std::mutex> lk(cmdMu_);
                if (cmdQueue_.empty()) break;
                c = cmdQueue_.front();
                cmdQueue_.pop_front();
            }

            if (!mgr) mgr = AcquireGsmtcManager();
            bool lostMgr = false;
            ComPtr<IInspectable> sess = GetCurrentSession(mgr.Get(), &lostMgr);
            if (lostMgr || !sess) {
                mgr = AcquireGsmtcManager();
                sess = GetCurrentSession(mgr.Get());
            }
            if (sess) {
                if (c.cmd == 4) {
                    ComPtr<IInspectable> op;
                    using SeekFn = HRESULT(STDMETHODCALLTYPE*)(void*, int64_t, IInspectable**);
                    if (SUCCEEDED(VtblFn<SeekFn>(sess.Get(), 24)(sess.Get(), c.seekTicks, op.Put())) && op) {
                        uint8_t ok = 0;
                        AwaitOpResult(op.Get(), &ok);
                    }
                } else if (c.cmd == 1) {
                    using TryFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                    int curStatus = -1;
                    ComPtr<IInspectable> pInfo;
                    using GetPbFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                    if (SUCCEEDED(VtblFn<GetPbFn>(sess.Get(), 9)(sess.Get(), pInfo.Put())) && pInfo) {
                        using GetStatusFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
                        VtblFn<GetStatusFn>(pInfo.Get(), 7)(pInfo.Get(), &curStatus);
                    }
                    bool currentlyPlaying = (curStatus == 4);
                    if (curStatus < 0 || currentlyPlaying != c.targetPlay) {
                        // Prefer explicit TryPlayAsync (slot 10) / TryPauseAsync (slot 11), fallback to TryTogglePlayPauseAsync (slot 20)
                        size_t primarySlot = (curStatus < 0) ? 20 : (c.targetPlay ? 10 : 11);
                        uint8_t ok = 0;
                        ComPtr<IInspectable> op;
                        if (SUCCEEDED(VtblFn<TryFn>(sess.Get(), primarySlot)(sess.Get(), op.Put())) && op) {
                            AwaitOpResult(op.Get(), &ok);
                        }
                        if (!ok && primarySlot != 20) {
                            ComPtr<IInspectable> op2;
                            if (SUCCEEDED(VtblFn<TryFn>(sess.Get(), 20)(sess.Get(), op2.Put())) && op2) {
                                AwaitOpResult(op2.Get(), &ok);
                            }
                        }
                    }
                } else {
                    size_t slot = (c.cmd == 2) ? 16 : 17; // TrySkipNextAsync / TrySkipPreviousAsync
                    ComPtr<IInspectable> op;
                    using TryFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                    if (SUCCEEDED(VtblFn<TryFn>(sess.Get(), slot)(sess.Get(), op.Put())) && op) {
                        uint8_t ok = 0;
                        AwaitOpResult(op.Get(), &ok);
                    }
                }
            }
            if (wakeEvent_) SetEvent(wakeEvent_);
        }
    }

    mgr.Reset();
    RoUninitialize();
}

void MediaController::SendCommand(int cmd) {
    EnqueueCmd({cmd, true, 0});
}

void MediaController::PlayPause() {
    bool targetPlay = true;
    bool hasSess = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        hasSess = info_.hasSession;
        if (hasSess) {
            targetPlay = !info_.isPlaying;
            if (!targetPlay && info_.isPlaying && lastSnapshotMs_ > 0) {
                double elapsedSec = static_cast<double>(GetTickCount64() - lastSnapshotMs_) / 1000.0;
                double livePos = info_.positionSec + std::clamp(elapsedSec, 0.0, 2.0) * std::clamp(info_.playbackRate, 0.25, 4.0);
                if (info_.durationSec > 0.0) livePos = std::min(livePos, info_.durationSec);
                info_.positionSec = livePos;
            }
            info_.isPlaying = targetPlay;
            pendingPlayTarget_ = targetPlay ? 1 : 0;
            pendingPlayUntilMs_ = GetTickCount64() + 950;
            optimisticPosSec_ = info_.positionSec;
            fastPollCount_ = 4;
        }
    }
    EnqueueCmd({1, hasSess ? targetPlay : true, 0});
}

void MediaController::Next() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        fastPollCount_ = 4;
    }
    EnqueueCmd({2, false, 0});
}

void MediaController::Previous() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        fastPollCount_ = 4;
    }
    EnqueueCmd({3, false, 0});
}

void MediaController::Seek(double positionSec) {
    double startSec = 0.0;
    double clamped = std::max(0.0, positionSec);
    {
        std::lock_guard<std::mutex> lk(mu_);
        startSec = info_.startTimeSec;
        if (info_.durationSec > 0.0) clamped = std::min(clamped, info_.durationSec);
        info_.positionSec = clamped;
        hasPendingSeek_ = true;
        pendingSeekSec_ = clamped;
        pendingSeekUntilMs_ = GetTickCount64() + 850;
        fastPollCount_ = 4;
    }
    int64_t ticks = static_cast<int64_t>(std::max(0.0, startSec + clamped) * 10000000.0);
    EnqueueCmd({4, false, ticks});
}

void MediaController::SetMasterVolume(float level01) {
    level01 = std::clamp(level01, 0.0f, 1.0f);
    if (auto vol = GetEndpointVolume(eRender, eMultimedia)) {
        vol->SetMasterVolumeLevelScalar(level01, nullptr);
        std::lock_guard<std::mutex> lk(mu_);
        info_.masterVolume = level01;
    }
}

void MediaController::ToggleMute() {
    if (auto vol = GetEndpointVolume(eRender, eMultimedia)) {
        BOOL muted = FALSE;
        if (SUCCEEDED(vol->GetMute(&muted))) {
            vol->SetMute(!muted, nullptr);
            std::lock_guard<std::mutex> lk(mu_);
            info_.masterMuted = !muted;
        }
    }
}

void MediaController::AdjustMasterVolume(float delta01) {
    if (auto vol = GetEndpointVolume(eRender, eMultimedia)) {
        float cur = 0.5f;
        if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&cur))) {
            float next = std::clamp(cur + delta01, 0.0f, 1.0f);
            vol->SetMasterVolumeLevelScalar(next, nullptr);
            if (delta01 > 0) vol->SetMute(FALSE, nullptr);
            std::lock_guard<std::mutex> lk(mu_);
            info_.masterVolume = next;
            if (delta01 > 0) info_.masterMuted = false;
        }
    }
}

bool MediaController::ToggleMicMute() {
    if (auto vol = GetEndpointVolume(eCapture, eCommunications)) {
        BOOL muted = FALSE;
        if (SUCCEEDED(vol->GetMute(&muted))) {
            BOOL nextMute = !muted;
            vol->SetMute(nextMute, nullptr);
            std::lock_guard<std::mutex> lk(mu_);
            info_.micMuted = (nextMute != FALSE);
            return info_.micMuted;
        }
    }
    return false;
}

std::wstring MediaController::CycleOutputDevice() {
    std::wstring curId, curName;
    auto devs = EnumerateOutputDevices(curId, curName);
    if (devs.size() < 2) return curName;

    size_t idx = 0;
    for (size_t i = 0; i < devs.size(); i++) {
        if (devs[i].isDefault) { idx = (i + 1) % devs.size(); break; }
    }
    const auto& nextDev = devs[idx];

    ComPtr<IUnknown> pc;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient_Local, nullptr, CLSCTX_ALL, IID_IPolicyConfig_Local, pc.PutVoid())) && pc) {
        using SetDefFn = HRESULT(STDMETHODCALLTYPE*)(void*, PCWSTR, ERole);
        auto fn = VtblFn<SetDefFn>(pc.Get(), 13);
        fn(pc.Get(), nextDev.id.c_str(), eConsole);
        fn(pc.Get(), nextDev.id.c_str(), eMultimedia);
        fn(pc.Get(), nextDev.id.c_str(), eCommunications);
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        info_.activeOutputId = nextDev.id;
        info_.activeOutputName = nextDev.name;
        info_.outputs = std::move(devs);
    }
    return nextDev.name;
}

void MediaController::WorkerLoop() {
    RoInitialize(RO_INIT_MULTITHREADED);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IInspectable> mgr = AcquireGsmtcManager();
    std::wstring lastKey;
    std::vector<uint8_t> cachedArt;
    uint64_t artVersion = 1;
    int artRetries = 0;
    std::vector<AudioOutputDevice> cachedOutputs;
    std::wstring cachedOutId, cachedOutName;
    int pollCount = 0;
    bool lastWasPlaying = false;
    HANDLE waits[2] = { stopEvent_, wakeEvent_ };

    for (;;) {
        if (!mgr) mgr = AcquireGsmtcManager();
        MediaInfo next;

        if (auto vol = GetEndpointVolume(eRender, eMultimedia)) {
            float scalar = 0.5f;
            BOOL muted = FALSE;
            if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&scalar))) next.masterVolume = scalar;
            if (SUCCEEDED(vol->GetMute(&muted))) next.masterMuted = (muted != FALSE);
        }

        if (auto micVol = GetEndpointVolume(eCapture, eCommunications)) {
            BOOL micMuted = FALSE;
            if (SUCCEEDED(micVol->GetMute(&micMuted))) next.micMuted = (micMuted != FALSE);
        }
        next.micActive = CheckCaptureMicActive();

        if (pollCount % 4 == 0) {
            cachedOutputs = EnumerateOutputDevices(cachedOutId, cachedOutName);
        }
        pollCount++;
        next.outputs = cachedOutputs;
        next.activeOutputId = cachedOutId;
        next.activeOutputName = cachedOutName;

        bool lostMgr = false;
        ComPtr<IInspectable> sess = GetCurrentSession(mgr.Get(), &lostMgr);
        if (lostMgr) mgr.Reset();
        if (sess) {
            next.hasSession = true;
            using GetStrFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING*);
            HSTRING appHs = nullptr;
            if (SUCCEEDED(VtblFn<GetStrFn>(sess.Get(), 6)(sess.Get(), &appHs)))
                next.appId = HStringToWide(appHs);

            double playbackRate = 1.0;
            ComPtr<IInspectable> pInfo;
            using GetPbFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
            if (SUCCEEDED(VtblFn<GetPbFn>(sess.Get(), 9)(sess.Get(), pInfo.Put())) && pInfo) {
                int pbStatus = 0;
                using GetStatusFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
                if (SUCCEEDED(VtblFn<GetStatusFn>(pInfo.Get(), 7)(pInfo.Get(), &pbStatus)))
                    next.isPlaying = (pbStatus == 4);

                ComPtr<IInspectable> rateRef;
                using GetRefFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                if (SUCCEEDED(VtblFn<GetRefFn>(pInfo.Get(), 10)(pInfo.Get(), rateRef.Put())) && rateRef) {
                    using GetRateValFn = HRESULT(STDMETHODCALLTYPE*)(void*, double*);
                    double r = 1.0;
                    if (SUCCEEDED(VtblFn<GetRateValFn>(rateRef.Get(), 6)(rateRef.Get(), &r)) && r > 0.05 && r <= 8.0) {
                        playbackRate = r;
                    }
                }
            }
            next.playbackRate = playbackRate;

            ComPtr<IInspectable> tl;
            if (SUCCEEDED(VtblFn<GetPbFn>(sess.Get(), 8)(sess.Get(), tl.Put())) && tl) {
                using GetTimeFn = HRESULT(STDMETHODCALLTYPE*)(void*, int64_t*);
                int64_t startTicks = 0, endTicks = 0, posTicks = 0, lastUpdTicks = 0;
                if (SUCCEEDED(VtblFn<GetTimeFn>(tl.Get(), 6)(tl.Get(), &startTicks)))
                    next.startTimeSec = std::max(0.0, startTicks / 10000000.0);
                if (SUCCEEDED(VtblFn<GetTimeFn>(tl.Get(), 7)(tl.Get(), &endTicks)))
                    next.durationSec = std::max(0.0, (endTicks - startTicks) / 10000000.0);
                if (SUCCEEDED(VtblFn<GetTimeFn>(tl.Get(), 10)(tl.Get(), &posTicks))) {
                    double posSec = std::max(0.0, (posTicks - startTicks) / 10000000.0);
                    // Extrapolate live playhead from Position + (NowUtc - LastUpdatedTime) when playing
                    // so Chromium/Brave sessions that only emit sparse timeline updates stay synced.
                    if (next.isPlaying &&
                        SUCCEEDED(VtblFn<GetTimeFn>(tl.Get(), 11)(tl.Get(), &lastUpdTicks)) &&
                        lastUpdTicks > 0) {
                        FILETIME ftNow{};
                        GetSystemTimeAsFileTime(&ftNow);
                        ULARGE_INTEGER uiNow{};
                        uiNow.LowPart = ftNow.dwLowDateTime;
                        uiNow.HighPart = ftNow.dwHighDateTime;
                        int64_t elapsedTicks = static_cast<int64_t>(uiNow.QuadPart) - lastUpdTicks;
                        if (elapsedTicks > 0 && elapsedTicks < 86400LL * 10000000LL) {
                            posSec += (elapsedTicks / 10000000.0) * playbackRate;
                        }
                    }
                    if (next.durationSec > 0.0) posSec = std::clamp(posSec, 0.0, next.durationSec);
                    next.positionSec = posSec;
                }
            }

            ComPtr<IInspectable> propsOp;
            using GetPropsAsyncFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
            if (SUCCEEDED(VtblFn<GetPropsAsyncFn>(sess.Get(), 7)(sess.Get(), propsOp.Put())) && propsOp) {
                ComPtr<IInspectable> props;
                if (AwaitOpResult(propsOp.Get(), props.Put()) && props) {
                    HSTRING tHs = nullptr, aHs = nullptr;
                    if (SUCCEEDED(VtblFn<GetStrFn>(props.Get(), 6)(props.Get(), &tHs)))
                        next.title = HStringToWide(tHs);
                    if (SUCCEEDED(VtblFn<GetStrFn>(props.Get(), 9)(props.Get(), &aHs)))
                        next.artist = HStringToWide(aHs);

                    int pbType = 0;
                    ComPtr<IInspectable> pbTypeRef;
                    using GetRefFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                    if (SUCCEEDED(VtblFn<GetRefFn>(props.Get(), 14)(props.Get(), pbTypeRef.Put())) && pbTypeRef) {
                        using GetValFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
                        VtblFn<GetValFn>(pbTypeRef.Get(), 6)(pbTypeRef.Get(), &pbType);
                    }
                    next.isMusic = ClassifyIsMusic(next.appId, pbType);

                    std::wstring key = next.title + L"|" + next.artist + L"|" + next.appId + (next.isMusic ? L"|M" : L"|V");
                    if (key != lastKey) {
                        lastKey = key;
                        artRetries = 0;
                        cachedArt.clear();
                        artVersion++;
                    }
                    if (cachedArt.empty() && artRetries < 12) {
                        artRetries++;
                        ComPtr<IInspectable> thumb;
                        using GetThumbFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                        if (SUCCEEDED(VtblFn<GetThumbFn>(props.Get(), 15)(props.Get(), thumb.Put())) && thumb) {
                            cachedArt = ReadThumbnailBytes(thumb.Get());
                            if (!cachedArt.empty()) artVersion++;
                        }
                    }
                    next.artBytes = cachedArt;
                    next.artVersion = artVersion;
                    // Extract dual palette from cover art for music theme blending only (video/browser keeps wallpaper theme)
                    if (!cachedArt.empty() && next.isMusic) {
                        D2D1_COLOR_F songPrim, songSec;
                        if (ExtractDualPaletteFromWic(cachedArt.data(), cachedArt.size(), songPrim, songSec)) {
                            next.songColorsAvailable = true;
                            next.songPrimary = songPrim;
                            next.songSecondary = songSec;
                            next.videoAccentColor = songPrim;
                            next.videoAccentAvailable = true;
                        }
                    }
                }
            }
        } else {
            lastKey.clear();
            if (!cachedArt.empty()) {
                cachedArt.clear();
                artVersion++;
            }
            next.artVersion = artVersion;
        }

        // Fallback: sync island theme to Windows taskbar accent color for video playback
        if (!next.videoAccentAvailable) {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\DWM",
                              0, KEY_READ, &hk) == ERROR_SUCCESS) {
                DWORD accentColor = 0;
                DWORD cbSize = sizeof(DWORD);
                if (RegQueryValueExW(hk, L"ColorizationColor", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(&accentColor), &cbSize) == ERROR_SUCCESS) {
                    next.videoAccentColor = D2D1::ColorF(
                        ((accentColor >> 16) & 0xFF) / 255.0f,
                        ((accentColor >> 8) & 0xFF) / 255.0f,
                        (accentColor & 0xFF) / 255.0f,
                        1.0f);
                    next.videoAccentAvailable = true;
                }
                RegCloseKey(hk);
            }
        }

        int remFast = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            uint64_t nowMs = GetTickCount64();
            if (pendingPlayTarget_ != -1) {
                if (next.isPlaying == (pendingPlayTarget_ == 1)) {
                    pendingPlayTarget_ = -1;
                    pendingPlayUntilMs_ = 0;
                } else if (nowMs < pendingPlayUntilMs_) {
                    next.isPlaying = (pendingPlayTarget_ == 1);
                    if (!next.isPlaying) next.positionSec = optimisticPosSec_;
                } else {
                    pendingPlayTarget_ = -1;
                    pendingPlayUntilMs_ = 0;
                }
            }
            if (hasPendingSeek_) {
                if (nowMs < pendingSeekUntilMs_ && std::fabs(next.positionSec - pendingSeekSec_) > 0.75) {
                    next.positionSec = pendingSeekSec_;
                } else {
                    hasPendingSeek_ = false;
                    pendingSeekUntilMs_ = 0;
                }
            }
            if (fastPollCount_ > 0) {
                fastPollCount_--;
                remFast = fastPollCount_;
            }
            lastWasPlaying = next.isPlaying;
            lastSnapshotMs_ = nowMs;
            info_ = std::move(next);
        }

        DWORD waitMs = (remFast > 0) ? 90 : (lastWasPlaying ? 350 : 650);
        if (WaitForMultipleObjects(2, waits, FALSE, waitMs) == WAIT_OBJECT_0) break;
    }

    mgr.Reset();
    RoUninitialize();
    CoUninitialize();
}

namespace {

void Radix2Fft(float* re, float* im, int n) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    constexpr double kPi = 3.14159265358979323846;
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * kPi / static_cast<double>(len);
        float wlenRe = static_cast<float>(std::cos(ang));
        float wlenIm = static_cast<float>(std::sin(ang));
        for (int i = 0; i < n; i += len) {
            float wRe = 1.0f;
            float wIm = 0.0f;
            int half = len >> 1;
            for (int j = 0; j < half; j++) {
                float uRe = re[i + j];
                float uIm = im[i + j];
                float vRe = re[i + j + half] * wRe - im[i + j + half] * wIm;
                float vIm = re[i + j + half] * wIm + im[i + j + half] * wRe;
                re[i + j] = uRe + vRe;
                im[i + j] = uIm + vIm;
                re[i + j + half] = uRe - vRe;
                im[i + j + half] = uIm - vIm;
                float nextWRe = wRe * wlenRe - wIm * wlenIm;
                wIm = wRe * wlenIm + wIm * wlenRe;
                wRe = nextWRe;
            }
        }
    }
}

bool InitLoopback(IMMDeviceEnumerator* enumerator,
                  std::wstring& outDeviceId,
                  ComPtr<IAudioClient>& outClient,
                  ComPtr<IAudioCaptureClient>& outCapture,
                  int& outSampleRate,
                  int& outChannels,
                  bool& outIsFloat,
                  int& outBytesPerSample) {
    outClient.Reset();
    outCapture.Reset();
    outDeviceId.clear();
    if (!enumerator) return false;

    ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, dev.Put()))) {
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, dev.Put()))) return false;
    }
    if (!dev) return false;

    LPWSTR idRaw = nullptr;
    if (SUCCEEDED(dev->GetId(&idRaw)) && idRaw) {
        outDeviceId = idRaw;
        CoTaskMemFree(idRaw);
    }

    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, outClient.PutVoid())) || !outClient)
        return false;

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(outClient->GetMixFormat(&wf)) || !wf) {
        outClient.Reset();
        return false;
    }

    outSampleRate = static_cast<int>(wf->nSamplesPerSec);
    outChannels = std::max(1, static_cast<int>(wf->nChannels));
    outBytesPerSample = std::max(2, static_cast<int>(wf->wBitsPerSample / 8));
    outIsFloat = false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        outIsFloat = true;
    } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wf);
        if (ext->SubFormat.Data1 == 0x00000003u) outIsFloat = true; // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
    }

    HRESULT hr = outClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 400000, 0, wf, nullptr);
    CoTaskMemFree(wf);
    if (FAILED(hr)) {
        outClient.Reset();
        return false;
    }
    if (FAILED(outClient->GetService(__uuidof(IAudioCaptureClient), outCapture.PutVoid())) || !outCapture) {
        outClient.Reset();
        return false;
    }
    if (FAILED(outClient->Start())) {
        outCapture.Reset();
        outClient.Reset();
        return false;
    }
    return true;
}

} // namespace

void MediaController::AudioLoop() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    constexpr int N = 1024;
    std::array<float, N> hann{};
    constexpr double kPi = 3.14159265358979323846;
    for (int i = 0; i < N; i++) {
        hann[i] = 0.5f * (1.0f - static_cast<float>(std::cos(2.0 * kPi * i / (N - 1))));
    }

    std::array<float, N> ring{};
    int ringPos = 0;
    std::array<float, N> re{};
    std::array<float, N> im{};

    std::array<float, 6> smoothed{};
    float rollingPeak = 0.04f;
    float avgBass = 0.0f;
    float beatSmooth = 0.0f;

    ComPtr<IMMDeviceEnumerator> enumerator;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.Put()));

    std::wstring devId;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    int sampleRate = 48000;
    int channels = 2;
    bool isFloat = true;
    int bytesPerSample = 4;
    int devCheckTicks = 0;
    int silentTicks = 0;

    while (WaitForSingleObject(stopEvent_, (silentTicks > 40) ? 40 : 8) == WAIT_TIMEOUT) {
        if (!enumerator) {
            CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.Put()));
        }

        // Rebind cleanly if default output device switches (e.g. Headphones <-> Speakers)
        if (++devCheckTicks >= 120) {
            devCheckTicks = 0;
            if (enumerator) {
                ComPtr<IMMDevice> curDev;
                if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, curDev.Put())) && curDev) {
                    LPWSTR curRaw = nullptr;
                    if (SUCCEEDED(curDev->GetId(&curRaw)) && curRaw) {
                        if (devId != curRaw) {
                            client.Reset();
                            capture.Reset();
                        }
                        CoTaskMemFree(curRaw);
                    }
                }
            }
        }

        if (!capture) {
            if (!InitLoopback(enumerator.Get(), devId, client, capture, sampleRate, channels, isFloat, bytesPerSample)) {
                for (float& s : smoothed) s *= 0.80f;
                beatSmooth *= 0.80f;
                std::lock_guard<std::mutex> lk(specMu_);
                spectrum_ = smoothed;
                beatEnergy_ = beatSmooth;
                continue;
            }
        }

        bool gotSignal = false;
        UINT32 packetFrames = 0;
        while (capture && SUCCEEDED(capture->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            HRESULT hr = capture->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                capture.Reset();
                client.Reset();
                break;
            }
            if (FAILED(hr)) break;

            bool silent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) || !data;
            if (!silent) gotSignal = true;
            for (UINT32 f = 0; f < numFrames; f++) {
                float mono = 0.0f;
                if (!silent) {
                    if (isFloat && bytesPerSample == 4) {
                        const float* fp = reinterpret_cast<const float*>(data + f * channels * 4);
                        int chUse = std::min(channels, 2);
                        for (int c = 0; c < chUse; c++) mono += fp[c];
                        mono /= static_cast<float>(chUse);
                    } else if (!isFloat && bytesPerSample == 2) {
                        const int16_t* sp = reinterpret_cast<const int16_t*>(data + f * channels * 2);
                        int chUse = std::min(channels, 2);
                        for (int c = 0; c < chUse; c++) mono += static_cast<float>(sp[c]) / 32768.0f;
                        mono /= static_cast<float>(chUse);
                    }
                }
                ring[ringPos] = mono;
                ringPos = (ringPos + 1) % N;
            }
            capture->ReleaseBuffer(numFrames);
        }

        if (gotSignal) {
            silentTicks = 0;
            for (int i = 0; i < N; i++) {
                int idx = (ringPos + i) % N;
                re[i] = ring[idx] * hann[i];
                im[i] = 0.0f;
            }
            Radix2Fft(re.data(), im.data(), N);

            // 6 musical bands tuned for kick, bass, rhythm, vocals, snare/presence & hi-hats
            static constexpr float kBandHz[7] = {38.0f, 115.0f, 260.0f, 620.0f, 1500.0f, 3800.0f, 11500.0f};
            static constexpr float kTilt[6] = {0.86f, 1.04f, 1.38f, 1.88f, 2.55f, 3.65f};
            float nyquistStep = static_cast<float>(sampleRate) / static_cast<float>(N);

            std::array<float, 6> bands{};
            float frameMax = 0.0f;
            for (int b = 0; b < 6; b++) {
                int b0 = std::clamp(static_cast<int>(std::round(kBandHz[b] / nyquistStep)), 1, N / 2 - 2);
                int b1 = std::clamp(static_cast<int>(std::round(kBandHz[b + 1] / nyquistStep)), b0 + 1, N / 2 - 1);
                float sumSq = 0.0f;
                float peakMag = 0.0f;
                int count = std::max(1, b1 - b0);
                for (int k = b0; k < b1; k++) {
                    float mag = std::sqrt(re[k] * re[k] + im[k] * im[k]) / (static_cast<float>(N) * 0.25f);
                    sumSq += mag * mag;
                    if (mag > peakMag) peakMag = mag;
                }
                float rms = std::sqrt(sumSq / static_cast<float>(count));
                float val = (0.62f * peakMag + 0.38f * rms) * kTilt[b];
                bands[b] = val;
                if (val > frameMax) frameMax = val;
            }

            if (frameMax > rollingPeak) {
                rollingPeak += (frameMax - rollingPeak) * 0.32f;
            } else {
                rollingPeak = std::max(0.014f, rollingPeak * 0.986f);
            }

            float beatTarget = 0.0f;
            if (frameMax < 0.0008f) {
                for (int b = 0; b < 6; b++) {
                    smoothed[b] *= 0.71f;
                }
                beatSmooth *= 0.71f;
            } else {
                float ref = std::max(0.014f, rollingPeak * 0.79f);
                for (int b = 0; b < 6; b++) {
                    float norm = std::clamp(bands[b] / ref, 0.0f, 1.0f);
                    float shaped = std::pow(norm, 0.80f);
                    float k = (shaped > smoothed[b]) ? 0.72f : 0.28f;
                    smoothed[b] += (shaped - smoothed[b]) * k;
                }
                float punchRaw = std::clamp((bands[0] * 0.70f + bands[1] * 0.30f + bands[4] * 0.22f) / ref, 0.0f, 1.38f);
                avgBass += (punchRaw - avgBass) * 0.11f;
                float onset = std::max(0.0f, punchRaw - avgBass * 0.90f);
                beatTarget = std::clamp(onset * 2.55f + smoothed[0] * 0.42f, 0.0f, 1.0f);
                beatSmooth += (beatTarget - beatSmooth) * ((beatTarget > beatSmooth) ? 0.80f : 0.30f);
            }
        } else {
            silentTicks++;
            for (float& s : smoothed) s *= 0.74f;
            beatSmooth *= 0.74f;
            if (silentTicks > 10) rollingPeak = std::max(0.03f, rollingPeak * 0.97f);
        }

        {
            std::lock_guard<std::mutex> lk(specMu_);
            spectrum_ = smoothed;
            beatEnergy_ = beatSmooth;
        }
    }

    if (client) client->Stop();
    capture.Reset();
    client.Reset();
    enumerator.Reset();
    if (SUCCEEDED(coHr)) CoUninitialize();
}
