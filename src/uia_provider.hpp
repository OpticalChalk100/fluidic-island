#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <uiautomation.h>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace fluidic_uia {

struct ElementDesc {
    int runtimeId = 0;
    std::wstring name;
    std::wstring automationId;
    CONTROLTYPEID controlType = UIA_ButtonControlTypeId;
    UiaRect rect{};
    bool invocable = true;
    int tagA = 0;
    int tagB = 0;
    float centerDipX = 0.0f;
    float centerDipY = 0.0f;
};

class UiaHost {
public:
    ~UiaHost() { Shutdown(); }

    void Init(HWND hwnd, std::wstring rootName, std::wstring rootAutoId,
              CONTROLTYPEID rootType, UINT invokeMsg) {
        Shutdown();
        hwnd_ = hwnd;
        rootName_ = std::move(rootName);
        rootAutoId_ = std::move(rootAutoId);
        rootType_ = rootType;
        invokeMsg_ = invokeMsg;
        root_ = new RootProvider(this);
    }

    void Shutdown() {
        if (root_) {
            root_->DetachHost();
            if (hwnd_ && IsWindow(hwnd_)) {
                UiaReturnRawElementProvider(hwnd_, 0, 0, nullptr);
            }
            root_->Release();
            root_ = nullptr;
        }
        hwnd_ = nullptr;
        std::lock_guard<std::mutex> lk(mu_);
        items_.clear();
    }

    void UpdateSnapshot(const UiaRect& rootRect, std::vector<ElementDesc> items) {
        std::lock_guard<std::mutex> lk(mu_);
        rootRect_ = rootRect;
        items_ = std::move(items);
    }

    bool FindByRuntimeId(int runtimeId, ElementDesc& out) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& it : items_) {
            if (it.runtimeId == runtimeId) {
                out = it;
                return true;
            }
        }
        return false;
    }

    LRESULT HandleGetObject(HWND hwnd, WPARAM wp, LPARAM lp) {
        if (static_cast<long>(lp) == static_cast<long>(UiaRootObjectId) && root_) {
            return UiaReturnRawElementProvider(hwnd, wp, lp, static_cast<IRawElementProviderSimple*>(root_));
        }
        return 0;
    }

private:
    class RootProvider;
    class ItemProvider;

    class RootProvider final : public IRawElementProviderSimple,
                               public IRawElementProviderFragmentRoot,
                               public IRawElementProviderFragment {
    public:
        explicit RootProvider(UiaHost* host) : host_(host) {}

        void DetachHost() {
            std::lock_guard<std::mutex> lk(hostMu_);
            host_ = nullptr;
        }

        template <typename Fn>
        HRESULT WithHost(Fn&& fn) {
            std::lock_guard<std::mutex> lk(hostMu_);
            if (!host_) return UIA_E_ELEMENTNOTAVAILABLE;
            return fn(host_);
        }

        ULONG STDMETHODCALLTYPE AddRef() override {
            return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        ULONG STDMETHODCALLTYPE Release() override {
            ULONG c = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
            if (c == 0) delete this;
            return c;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_INVALIDARG;
            *ppv = nullptr;
            if (riid == IID_IUnknown || riid == __uuidof(IRawElementProviderSimple)) {
                *ppv = static_cast<IRawElementProviderSimple*>(this);
            } else if (riid == __uuidof(IRawElementProviderFragment)) {
                *ppv = static_cast<IRawElementProviderFragment*>(this);
            } else if (riid == __uuidof(IRawElementProviderFragmentRoot)) {
                *ppv = static_cast<IRawElementProviderFragmentRoot*>(this);
            } else {
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE get_ProviderOptions(enum ProviderOptions* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = static_cast<enum ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID propertyId, VARIANT* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            VariantInit(pRetVal);
            return WithHost([&](UiaHost* h) -> HRESULT {
                switch (propertyId) {
                    case UIA_ControlTypePropertyId:
                        pRetVal->vt = VT_I4;
                        pRetVal->lVal = h->rootType_;
                        break;
                    case UIA_NamePropertyId:
                        pRetVal->vt = VT_BSTR;
                        pRetVal->bstrVal = SysAllocString(h->rootName_.c_str());
                        break;
                    case UIA_AutomationIdPropertyId:
                        pRetVal->vt = VT_BSTR;
                        pRetVal->bstrVal = SysAllocString(h->rootAutoId_.c_str());
                        break;
                    case UIA_IsContentElementPropertyId:
                    case UIA_IsControlElementPropertyId:
                    case UIA_IsEnabledPropertyId:
                        pRetVal->vt = VT_BOOL;
                        pRetVal->boolVal = VARIANT_TRUE;
                        break;
                    case UIA_IsKeyboardFocusablePropertyId:
                    case UIA_HasKeyboardFocusPropertyId:
                        pRetVal->vt = VT_BOOL;
                        pRetVal->boolVal = VARIANT_FALSE;
                        break;
                    default:
                        break;
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return WithHost([&](UiaHost* h) -> HRESULT {
                return UiaHostProviderFromHwnd(h->hwnd_, pRetVal);
            });
        }

        HRESULT STDMETHODCALLTYPE Navigate(enum NavigateDirection direction, IRawElementProviderFragment** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return WithHost([&](UiaHost* h) -> HRESULT {
                std::lock_guard<std::mutex> lk(h->mu_);
                if (h->items_.empty()) return S_OK;
                if (direction == NavigateDirection_FirstChild) {
                    *pRetVal = new ItemProvider(this, h->items_.front().runtimeId);
                } else if (direction == NavigateDirection_LastChild) {
                    *pRetVal = new ItemProvider(this, h->items_.back().runtimeId);
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE get_BoundingRectangle(struct UiaRect* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            return WithHost([&](UiaHost* h) -> HRESULT {
                std::lock_guard<std::mutex> lk(h->mu_);
                if (h->rootRect_.width > 0.0 && h->rootRect_.height > 0.0) {
                    *pRetVal = h->rootRect_;
                } else {
                    RECT rc{};
                    GetWindowRect(h->hwnd_, &rc);
                    pRetVal->left = static_cast<double>(rc.left);
                    pRetVal->top = static_cast<double>(rc.top);
                    pRetVal->width = static_cast<double>(rc.right - rc.left);
                    pRetVal->height = static_cast<double>(rc.bottom - rc.top);
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE SetFocus() override { return S_OK; }

        HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = static_cast<IRawElementProviderFragmentRoot*>(this);
            AddRef();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return WithHost([&](UiaHost* h) -> HRESULT {
                std::lock_guard<std::mutex> lk(h->mu_);
                for (int i = static_cast<int>(h->items_.size()) - 1; i >= 0; i--) {
                    const auto& r = h->items_[i].rect;
                    if (x >= r.left && x < r.left + r.width && y >= r.top && y < r.top + r.height) {
                        *pRetVal = new ItemProvider(this, h->items_[i].runtimeId);
                        return S_OK;
                    }
                }
                *pRetVal = static_cast<IRawElementProviderFragment*>(this);
                AddRef();
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

    private:
        ~RootProvider() = default;
        std::atomic<long> refCount_{1};
        std::mutex hostMu_;
        UiaHost* host_ = nullptr;
    };

    class ItemProvider final : public IRawElementProviderSimple,
                               public IRawElementProviderFragment,
                               public IInvokeProvider {
    public:
        ItemProvider(RootProvider* root, int runtimeId) : root_(root), runtimeId_(runtimeId) {
            if (root_) root_->AddRef();
        }

        ULONG STDMETHODCALLTYPE AddRef() override {
            return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        ULONG STDMETHODCALLTYPE Release() override {
            ULONG c = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
            if (c == 0) delete this;
            return c;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_INVALIDARG;
            *ppv = nullptr;
            if (riid == IID_IUnknown || riid == __uuidof(IRawElementProviderSimple)) {
                *ppv = static_cast<IRawElementProviderSimple*>(this);
            } else if (riid == __uuidof(IRawElementProviderFragment)) {
                *ppv = static_cast<IRawElementProviderFragment*>(this);
            } else if (riid == __uuidof(IInvokeProvider)) {
                *ppv = static_cast<IInvokeProvider*>(this);
            } else {
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE get_ProviderOptions(enum ProviderOptions* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = static_cast<enum ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID patternId, IUnknown** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            return root_->WithHost([&](UiaHost* h) -> HRESULT {
                ElementDesc desc;
                if (!h->FindByRuntimeId(runtimeId_, desc)) return UIA_E_ELEMENTNOTAVAILABLE;
                if (patternId == UIA_InvokePatternId && desc.invocable) {
                    *pRetVal = static_cast<IInvokeProvider*>(this);
                    AddRef();
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID propertyId, VARIANT* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            VariantInit(pRetVal);
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            return root_->WithHost([&](UiaHost* h) -> HRESULT {
                ElementDesc desc;
                if (!h->FindByRuntimeId(runtimeId_, desc)) return UIA_E_ELEMENTNOTAVAILABLE;
                switch (propertyId) {
                    case UIA_ControlTypePropertyId:
                        pRetVal->vt = VT_I4;
                        pRetVal->lVal = desc.controlType;
                        break;
                    case UIA_NamePropertyId:
                        pRetVal->vt = VT_BSTR;
                        pRetVal->bstrVal = SysAllocString(desc.name.c_str());
                        break;
                    case UIA_AutomationIdPropertyId:
                        pRetVal->vt = VT_BSTR;
                        pRetVal->bstrVal = SysAllocString(desc.automationId.c_str());
                        break;
                    case UIA_IsContentElementPropertyId:
                    case UIA_IsControlElementPropertyId:
                    case UIA_IsEnabledPropertyId:
                        pRetVal->vt = VT_BOOL;
                        pRetVal->boolVal = VARIANT_TRUE;
                        break;
                    case UIA_IsOffscreenPropertyId:
                    case UIA_IsKeyboardFocusablePropertyId:
                    case UIA_HasKeyboardFocusPropertyId:
                        pRetVal->vt = VT_BOOL;
                        pRetVal->boolVal = VARIANT_FALSE;
                        break;
                    default:
                        break;
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE Navigate(enum NavigateDirection direction, IRawElementProviderFragment** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            return root_->WithHost([&](UiaHost* h) -> HRESULT {
                if (direction == NavigateDirection_Parent) {
                    *pRetVal = static_cast<IRawElementProviderFragment*>(root_);
                    root_->AddRef();
                    return S_OK;
                }
                std::lock_guard<std::mutex> lk(h->mu_);
                int idx = -1;
                for (int i = 0; i < static_cast<int>(h->items_.size()); i++) {
                    if (h->items_[i].runtimeId == runtimeId_) {
                        idx = i;
                        break;
                    }
                }
                if (idx < 0) return UIA_E_ELEMENTNOTAVAILABLE;
                if (direction == NavigateDirection_NextSibling && idx + 1 < static_cast<int>(h->items_.size())) {
                    *pRetVal = new ItemProvider(root_, h->items_[idx + 1].runtimeId);
                } else if (direction == NavigateDirection_PreviousSibling && idx > 0) {
                    *pRetVal = new ItemProvider(root_, h->items_[idx - 1].runtimeId);
                }
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            SAFEARRAY* psa = SafeArrayCreateVector(VT_I4, 0, 2);
            if (!psa) return E_OUTOFMEMORY;
            int idData[2] = { UiaAppendRuntimeId, runtimeId_ };
            for (LONG i = 0; i < 2; i++) SafeArrayPutElement(psa, &i, &idData[i]);
            *pRetVal = psa;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE get_BoundingRectangle(struct UiaRect* pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            return root_->WithHost([&](UiaHost* h) -> HRESULT {
                ElementDesc desc;
                if (!h->FindByRuntimeId(runtimeId_, desc)) return UIA_E_ELEMENTNOTAVAILABLE;
                *pRetVal = desc.rect;
                return S_OK;
            });
        }

        HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            *pRetVal = nullptr;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE SetFocus() override { return S_OK; }

        HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** pRetVal) override {
            if (!pRetVal) return E_INVALIDARG;
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            *pRetVal = static_cast<IRawElementProviderFragmentRoot*>(root_);
            root_->AddRef();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE Invoke() override {
            if (!root_) return UIA_E_ELEMENTNOTAVAILABLE;
            return root_->WithHost([&](UiaHost* h) -> HRESULT {
                if (!h->hwnd_ || !IsWindow(h->hwnd_)) return UIA_E_ELEMENTNOTAVAILABLE;
                PostMessageW(h->hwnd_, h->invokeMsg_, static_cast<WPARAM>(runtimeId_), 0);
                return S_OK;
            });
        }

    private:
        ~ItemProvider() {
            if (root_) root_->Release();
        }
        std::atomic<long> refCount_{1};
        RootProvider* root_ = nullptr;
        int runtimeId_ = 0;
    };

    HWND hwnd_ = nullptr;
    std::wstring rootName_;
    std::wstring rootAutoId_;
    CONTROLTYPEID rootType_ = UIA_PaneControlTypeId;
    UINT invokeMsg_ = WM_APP + 211;
    RootProvider* root_ = nullptr;
    std::mutex mu_;
    UiaRect rootRect_{};
    std::vector<ElementDesc> items_;
};

} // namespace fluidic_uia
