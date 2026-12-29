#include "winrt_extras.hpp"
#include <roapi.h>
#include <winstring.h>
#include <algorithm>
#include <cstring>

namespace {

constexpr GUID IID_IAsyncInfo_Wrt = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID IID_IBuffer_Wrt = {0x905a0fe0, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
constexpr GUID IID_IBufferFactory_Wrt = {0x71af914d, 0xc10f, 0x484b, {0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27}};
constexpr GUID IID_IBufferByteAccess_Wrt = {0x905a0fef, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
constexpr GUID IID_ISoftwareBitmapStatics_Wrt = {0xdf0385db, 0x672f, 0x4a9d, {0x80, 0x6e, 0xc2, 0x44, 0x2f, 0x34, 0x3e, 0x86}};
constexpr GUID IID_IOcrEngineStatics_Wrt = {0x5bffa85a, 0x3384, 0x3540, {0x99, 0x40, 0x69, 0x91, 0x20, 0xd4, 0x28, 0xa8}};
constexpr GUID IID_IOcrEngine_Wrt = {0x5a14bc41, 0x5b76, 0x3140, {0xb6, 0x80, 0x88, 0x25, 0x56, 0x26, 0x83, 0xac}};
constexpr GUID IID_IOcrResult_Wrt = {0x9bd235b2, 0x175b, 0x3d6a, {0x92, 0xe2, 0x38, 0x8c, 0x20, 0x6e, 0x2f, 0x63}};

constexpr GUID IID_IUserNotificationListenerStatics_Wrt = {0xff6123cf, 0x4386, 0x4aa3, {0xb7, 0x3d, 0xb8, 0x04, 0xe5, 0xb6, 0x3b, 0x23}};
constexpr GUID IID_IUserNotificationListener_Wrt = {0x62553e41, 0x8a06, 0x4cef, {0x82, 0x15, 0x60, 0x33, 0xa5, 0xbe, 0x4b, 0x03}};
constexpr GUID IID_IUserNotification_Wrt = {0xadf7e52f, 0x4e53, 0x42d5, {0x9c, 0x33, 0xeb, 0x5e, 0xa5, 0x15, 0xb2, 0x3e}};
constexpr GUID IID_INotification_Wrt = {0x108037fe, 0xeb76, 0x4f82, {0x97, 0xbc, 0xda, 0x07, 0x53, 0x0a, 0x2e, 0x20}};
constexpr GUID IID_INotificationVisual_Wrt = {0x68835b8e, 0xaa56, 0x4e11, {0x86, 0xd3, 0x5f, 0x9a, 0x69, 0x57, 0xbc, 0x5b}};
constexpr GUID IID_INotificationBinding_Wrt = {0xf29e4b85, 0x0370, 0x4ad3, {0xb4, 0xea, 0xda, 0x9e, 0x35, 0xe7, 0xea, 0xbf}};
constexpr GUID IID_IAdaptiveNotificationText_Wrt = {0x46d4a3be, 0x609a, 0x4326, {0xa4, 0x0b, 0xbf, 0xde, 0x87, 0x20, 0x34, 0xa3}};
constexpr GUID IID_IAppInfo_Wrt = {0xcf7f59b3, 0x6a09, 0x4de8, {0xa6, 0xc0, 0x57, 0x92, 0xd5, 0x68, 0x80, 0xd1}};
constexpr GUID IID_IAppDisplayInfo_Wrt = {0x1aeb1103, 0xe4d4, 0x41aa, {0xa4, 0xf6, 0xc4, 0xa2, 0x76, 0xe7, 0x9e, 0xac}};

struct HStr {
    HSTRING h = nullptr;
    explicit HStr(const wchar_t* s) {
        if (s) WindowsCreateString(s, static_cast<UINT32>(wcslen(s)), &h);
    }
    ~HStr() { if (h) WindowsDeleteString(h); }
    HStr(const HStr&) = delete;
    HStr& operator=(const HStr&) = delete;
    HSTRING Get() const { return h; }
};

std::wstring ConsumeHString(HSTRING h) {
    if (!h) return {};
    UINT32 len = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(h, &len);
    std::wstring out(raw ? raw : L"", len);
    WindowsDeleteString(h);
    return out;
}

template <typename Fn>
Fn WrtVtbl(void* obj, size_t slot) {
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(obj))[slot]);
}

bool AwaitWrtOp(IInspectable* op, DWORD timeoutMs = 2000) {
    if (!op) return false;
    IUnknown* info = nullptr;
    if (FAILED(op->QueryInterface(IID_IAsyncInfo_Wrt, reinterpret_cast<void**>(&info))) || !info) return false;
    using GetStatusFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
    auto getStatus = WrtVtbl<GetStatusFn>(info, 7);
    DWORD t0 = GetTickCount();
    int st = 0;
    while (GetTickCount() - t0 < timeoutMs) {
        if (FAILED(getStatus(info, &st))) break;
        if (st != 0) break;
        Sleep(8);
    }
    info->Release();
    return (st == 1);
}

bool GetWrtOpResult(IInspectable* op, IInspectable** outRes) {
    if (!AwaitWrtOp(op)) return false;
    using GetResFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    return SUCCEEDED(WrtVtbl<GetResFn>(op, 8)(op, outRes)) && (*outRes != nullptr);
}

bool GetWrtOpIntResult(IInspectable* op, int& outVal) {
    if (!AwaitWrtOp(op)) return false;
    using GetResFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
    return SUCCEEDED(WrtVtbl<GetResFn>(op, 8)(op, &outVal));
}

} // namespace

bool RunOfflineOcrOnBgra(const uint8_t* bgra, int width, int height, std::wstring& outText) {
    outText.clear();
    if (!bgra || width <= 0 || height <= 0) return false;

    HRESULT hrInit = RoInitialize(RO_INIT_MULTITHREADED);
    bool roInited = SUCCEEDED(hrInit);

    auto cleanup = [&]() {
        if (roInited) RoUninitialize();
    };

    uint32_t byteLen = static_cast<uint32_t>(width) * static_cast<uint32_t>(height) * 4u;
    ComPtr<IInspectable> bufStatics;
    if (FAILED(RoGetActivationFactory(HStr(L"Windows.Storage.Streams.Buffer").Get(), IID_IBufferFactory_Wrt, bufStatics.PutVoid())) || !bufStatics) {
        cleanup();
        return false;
    }

    ComPtr<IInspectable> ibuf;
    using CreateBufFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, IInspectable**);
    if (FAILED(WrtVtbl<CreateBufFn>(bufStatics.Get(), 6)(bufStatics.Get(), byteLen, ibuf.Put())) || !ibuf) {
        cleanup();
        return false;
    }

    ComPtr<IUnknown> byteAcc;
    if (SUCCEEDED(ibuf->QueryInterface(IID_IBufferByteAccess_Wrt, byteAcc.PutVoid())) && byteAcc) {
        BYTE* dst = nullptr;
        using BufFn = HRESULT(STDMETHODCALLTYPE*)(void*, BYTE**);
        if (SUCCEEDED(WrtVtbl<BufFn>(byteAcc.Get(), 3)(byteAcc.Get(), &dst)) && dst) {
            std::memcpy(dst, bgra, byteLen);
        }
        using PutLenFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32);
        ComPtr<IUnknown> bufIf;
        if (SUCCEEDED(ibuf->QueryInterface(IID_IBuffer_Wrt, bufIf.PutVoid())) && bufIf) {
            WrtVtbl<PutLenFn>(bufIf.Get(), 8)(bufIf.Get(), byteLen);
        }
    }

    ComPtr<IInspectable> sbStatics;
    if (FAILED(RoGetActivationFactory(HStr(L"Windows.Graphics.Imaging.SoftwareBitmap").Get(), IID_ISoftwareBitmapStatics_Wrt, sbStatics.PutVoid())) || !sbStatics) {
        cleanup();
        return false;
    }
    ComPtr<IInspectable> softBmp;
    using CopyBufFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, int, int, int, IInspectable**);
    ComPtr<IUnknown> ibufIf;
    ibuf->QueryInterface(IID_IBuffer_Wrt, ibufIf.PutVoid());
    // BitmapPixelFormat::Bgra8 = 87
    if (!ibufIf || FAILED(WrtVtbl<CopyBufFn>(sbStatics.Get(), 9)(sbStatics.Get(), ibufIf.Get(), 87, width, height, softBmp.Put())) || !softBmp) {
        cleanup();
        return false;
    }

    ComPtr<IInspectable> ocrStatics;
    if (FAILED(RoGetActivationFactory(HStr(L"Windows.Media.Ocr.OcrEngine").Get(), IID_IOcrEngineStatics_Wrt, ocrStatics.PutVoid())) || !ocrStatics) {
        cleanup();
        return false;
    }
    ComPtr<IInspectable> engine;
    using TryCreateFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
    if (FAILED(WrtVtbl<TryCreateFn>(ocrStatics.Get(), 10)(ocrStatics.Get(), engine.Put())) || !engine) {
        cleanup();
        return false;
    }

    ComPtr<IInspectable> ocrEngine;
    engine->QueryInterface(IID_IOcrEngine_Wrt, ocrEngine.PutVoid());
    if (!ocrEngine) {
        cleanup();
        return false;
    }

    ComPtr<IInspectable> op;
    using RecogFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, IInspectable**);
    if (SUCCEEDED(WrtVtbl<RecogFn>(ocrEngine.Get(), 6)(ocrEngine.Get(), softBmp.Get(), op.Put())) && op) {
        ComPtr<IInspectable> ocrRes;
        if (GetWrtOpResult(op.Get(), ocrRes.Put()) && ocrRes) {
            ComPtr<IInspectable> resIf;
            ocrRes->QueryInterface(IID_IOcrResult_Wrt, resIf.PutVoid());
            if (resIf) {
                HSTRING htxt = nullptr;
                using GetTxtFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING*);
                if (SUCCEEDED(WrtVtbl<GetTxtFn>(resIf.Get(), 8)(resIf.Get(), &htxt)) && htxt) {
                    outText = ConsumeHString(htxt);
                }
            }
        }
    }
    cleanup();
    return !outText.empty();
}

bool RunOfflineOcrOnFile(const std::wstring& imagePath, std::wstring& outText) {
    outText.clear();
    if (imagePath.empty()) return false;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put()))) || !wic) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(imagePath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, dec.Put())) || !dec) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, fr.Put())) || !fr) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return false;
    }
    UINT w = 0, h = 0;
    fr->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 8192 || h > 8192) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return false;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.Put())) ||
        FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return false;
    }
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    bool ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()));
    conv.Reset(); fr.Reset(); dec.Reset(); wic.Reset();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    if (!ok) return false;
    return RunOfflineOcrOnBgra(px.data(), static_cast<int>(w), static_cast<int>(h), outText);
}

// --- ToastNotificationWatcher ---

ToastNotificationWatcher::ToastNotificationWatcher() = default;
ToastNotificationWatcher::~ToastNotificationWatcher() { Stop(); }

void ToastNotificationWatcher::Start(HWND notifyHwnd, UINT notifyMsg) {
    if (running_) return;
    notifyHwnd_ = notifyHwnd;
    notifyMsg_ = notifyMsg;
    stopEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    running_ = true;
    thread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<ToastNotificationWatcher*>(p)->WorkerLoop();
        return 0;
    }, this, 0, nullptr);
}

void ToastNotificationWatcher::Stop() {
    running_ = false;
    if (stopEv_) SetEvent(stopEv_);
    if (thread_) {
        WaitForSingleObject(thread_, 1500);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stopEv_) {
        CloseHandle(stopEv_);
        stopEv_ = nullptr;
    }
}

void ToastNotificationWatcher::SetEnabled(bool enabled) { enabled_ = enabled; }

bool ToastNotificationWatcher::PopLatest(CapturedToastNotif& outLatest, int& outUnreadCount) {
    std::lock_guard<std::mutex> lk(mu_);
    outUnreadCount = unreadCount_;
    if (pending_.empty()) return false;
    outLatest = pending_.back();
    return true;
}

void ToastNotificationWatcher::ClearUnread() {
    std::lock_guard<std::mutex> lk(mu_);
    pending_.clear();
    unreadCount_ = 0;
}

void ToastNotificationWatcher::DismissNotification(uint32_t id) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
            [id](const CapturedToastNotif& c) { return c.id == id; }), pending_.end());
        unreadCount_ = static_cast<int>(pending_.size());
    }
    if (id == 0) return;
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    ComPtr<IInspectable> statics, listener;
    if (SUCCEEDED(RoGetActivationFactory(HStr(L"Windows.UI.Notifications.Management.UserNotificationListener").Get(),
                                         IID_IUserNotificationListenerStatics_Wrt, statics.PutVoid())) && statics) {
        using GetCurFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
        if (SUCCEEDED(WrtVtbl<GetCurFn>(statics.Get(), 6)(statics.Get(), listener.Put())) && listener) {
            ComPtr<IInspectable> lIf;
            listener->QueryInterface(IID_IUserNotificationListener_Wrt, lIf.PutVoid());
            if (lIf) {
                using RemFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32);
                WrtVtbl<RemFn>(lIf.Get(), 13)(lIf.Get(), id);
            }
        }
    }
    if (SUCCEEDED(hr)) RoUninitialize();
}

void ToastNotificationWatcher::WorkerLoop() {
    HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
    ComPtr<IInspectable> listener;

    auto ensureListener = [&]() -> bool {
        if (!listener) {
            ComPtr<IInspectable> statics, raw;
            if (FAILED(RoGetActivationFactory(HStr(L"Windows.UI.Notifications.Management.UserNotificationListener").Get(),
                                              IID_IUserNotificationListenerStatics_Wrt, statics.PutVoid())) || !statics)
                return false;
            using GetCurFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
            if (FAILED(WrtVtbl<GetCurFn>(statics.Get(), 6)(statics.Get(), raw.Put())) || !raw) return false;
            raw->QueryInterface(IID_IUserNotificationListener_Wrt, listener.PutVoid());
            if (!listener) return false;
        }
        int status = 0;
        using GetAccFn = HRESULT(STDMETHODCALLTYPE*)(void*, int*);
        if (SUCCEEDED(WrtVtbl<GetAccFn>(listener.Get(), 7)(listener.Get(), &status))) {
            if (status != 1) { // Not Allowed yet
                ComPtr<IInspectable> op;
                using ReqFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
                if (SUCCEEDED(WrtVtbl<ReqFn>(listener.Get(), 6)(listener.Get(), op.Put())) && op) {
                    GetWrtOpIntResult(op.Get(), status);
                }
            }
            accessAllowed_ = (status == 1);
            return accessAllowed_;
        }
        return false;
    };

    bool seededInitial = false;
    while (running_ && WaitForSingleObject(stopEv_, 1200) == WAIT_TIMEOUT) {
        if (!enabled_) continue;
        if (!ensureListener()) continue;

        ComPtr<IInspectable> op;
        using GetNotifsFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, IInspectable**);
        if (FAILED(WrtVtbl<GetNotifsFn>(listener.Get(), 10)(listener.Get(), 1 /*Toast*/, op.Put())) || !op) continue;
        ComPtr<IInspectable> list;
        if (!GetWrtOpResult(op.Get(), list.Put()) || !list) continue;

        using GetSizeFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32*);
        using GetAtFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, IInspectable**);
        UINT32 count = 0;
        if (FAILED(WrtVtbl<GetSizeFn>(list.Get(), 7)(list.Get(), &count))) continue;

        std::vector<CapturedToastNotif> newOnes;
        for (UINT32 i = 0; i < count; i++) {
            ComPtr<IInspectable> unRaw, un;
            if (FAILED(WrtVtbl<GetAtFn>(list.Get(), 6)(list.Get(), i, unRaw.Put())) || !unRaw) continue;
            unRaw->QueryInterface(IID_IUserNotification_Wrt, un.PutVoid());
            if (!un) continue;

            UINT32 id = 0;
            using GetIdFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32*);
            if (FAILED(WrtVtbl<GetIdFn>(un.Get(), 8)(un.Get(), &id)) || id == 0) continue;

            bool alreadySeen = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                alreadySeen = (std::find(seenIds_.begin(), seenIds_.end(), id) != seenIds_.end());
            }
            if (alreadySeen) continue;

            CapturedToastNotif item;
            item.id = id;
            item.receivedAt = std::chrono::steady_clock::now();

            ComPtr<IInspectable> appRaw, appIf;
            using GetAppFn = HRESULT(STDMETHODCALLTYPE*)(void*, IInspectable**);
            if (SUCCEEDED(WrtVtbl<GetAppFn>(un.Get(), 7)(un.Get(), appRaw.Put())) && appRaw) {
                appRaw->QueryInterface(IID_IAppInfo_Wrt, appIf.PutVoid());
                if (appIf) {
                    HSTRING ha = nullptr;
                    using GetStrFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING*);
                    if (SUCCEEDED(WrtVtbl<GetStrFn>(appIf.Get(), 7)(appIf.Get(), &ha)) && ha) {
                        item.aumid = ConsumeHString(ha);
                    }
                    ComPtr<IInspectable> dispRaw, dispIf;
                    if (SUCCEEDED(WrtVtbl<GetAppFn>(appIf.Get(), 8)(appIf.Get(), dispRaw.Put())) && dispRaw) {
                        dispRaw->QueryInterface(IID_IAppDisplayInfo_Wrt, dispIf.PutVoid());
                        if (dispIf) {
                            HSTRING hd = nullptr;
                            if (SUCCEEDED(WrtVtbl<GetStrFn>(dispIf.Get(), 6)(dispIf.Get(), &hd)) && hd) {
                                item.appName = ConsumeHString(hd);
                            }
                        }
                    }
                }
            }
            if (item.appName.empty()) item.appName = L"Windows";

            ComPtr<IInspectable> nRaw, nIf;
            if (SUCCEEDED(WrtVtbl<GetAppFn>(un.Get(), 6)(un.Get(), nRaw.Put())) && nRaw) {
                nRaw->QueryInterface(IID_INotification_Wrt, nIf.PutVoid());
                if (nIf) {
                    ComPtr<IInspectable> vRaw, vIf;
                    if (SUCCEEDED(WrtVtbl<GetAppFn>(nIf.Get(), 8)(nIf.Get(), vRaw.Put())) && vRaw) {
                        vRaw->QueryInterface(IID_INotificationVisual_Wrt, vIf.PutVoid());
                        if (vIf) {
                            ComPtr<IInspectable> bRaw, bIf;
                            using GetBindFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING, IInspectable**);
                            if (SUCCEEDED(WrtVtbl<GetBindFn>(vIf.Get(), 9)(vIf.Get(), HStr(L"ToastGeneric").Get(), bRaw.Put())) && bRaw) {
                                bRaw->QueryInterface(IID_INotificationBinding_Wrt, bIf.PutVoid());
                                if (bIf) {
                                    ComPtr<IInspectable> txtList;
                                    if (SUCCEEDED(WrtVtbl<GetAppFn>(bIf.Get(), 11)(bIf.Get(), txtList.Put())) && txtList) {
                                        UINT32 tcnt = 0;
                                        if (SUCCEEDED(WrtVtbl<GetSizeFn>(txtList.Get(), 7)(txtList.Get(), &tcnt))) {
                                            for (UINT32 ti = 0; ti < tcnt; ti++) {
                                                ComPtr<IInspectable> tRaw, tIf;
                                                if (SUCCEEDED(WrtVtbl<GetAtFn>(txtList.Get(), 6)(txtList.Get(), ti, tRaw.Put())) && tRaw) {
                                                    tRaw->QueryInterface(IID_IAdaptiveNotificationText_Wrt, tIf.PutVoid());
                                                    if (tIf) {
                                                        HSTRING ht = nullptr;
                                                        using GetTxtFn = HRESULT(STDMETHODCALLTYPE*)(void*, HSTRING*);
                                                        if (SUCCEEDED(WrtVtbl<GetTxtFn>(tIf.Get(), 6)(tIf.Get(), &ht)) && ht) {
                                                            std::wstring s = ConsumeHString(ht);
                                                            if (!s.empty()) {
                                                                if (item.title.empty()) item.title = s;
                                                                else {
                                                                    if (!item.body.empty()) item.body += L" ";
                                                                    item.body += s;
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lk(mu_);
                seenIds_.push_back(id);
                if (seenIds_.size() > 256) seenIds_.erase(seenIds_.begin());
            }
            if (seededInitial) {
                newOnes.push_back(std::move(item));
            }
        }
        seededInitial = true;

        if (!newOnes.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& no : newOnes) pending_.push_back(std::move(no));
            if (pending_.size() > 16) pending_.erase(pending_.begin(), pending_.begin() + (pending_.size() - 16));
            unreadCount_ = static_cast<int>(pending_.size());
            if (notifyHwnd_ && IsWindow(notifyHwnd_)) {
                PostMessageW(notifyHwnd_, notifyMsg_, 0, 0);
            }
        }
    }

    listener.Reset();
    if (SUCCEEDED(hrRo)) RoUninitialize();
}
