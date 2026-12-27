#include "screen_overlay.hpp"
#include <uiautomation.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace {

bool EncodeHbitmapToJpeg(HBITMAP hBmp, int w, int h, std::vector<uint8_t>& outJpeg, int maxWidthPx = 0) {
    outJpeg.clear();
    if (!hBmp || w <= 0 || h <= 0) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put()))) || !wic)
        return false;

    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(wic->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapIgnoreAlpha, wicBmp.Put())) || !wicBmp)
        return false;

    ComPtr<IWICBitmapScaler> scaler;
    IWICBitmapSource* src = wicBmp.Get();
    UINT outW = static_cast<UINT>(w);
    UINT outH = static_cast<UINT>(h);
    if (maxWidthPx > 0 && w > maxWidthPx) {
        outW = static_cast<UINT>(maxWidthPx);
        outH = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<double>(h) * maxWidthPx / w)));
        if (SUCCEEDED(wic->CreateBitmapScaler(scaler.Put())) && scaler &&
            SUCCEEDED(scaler->Initialize(wicBmp.Get(), outW, outH, WICBitmapInterpolationModeFant))) {
            src = scaler.Get();
        } else {
            outW = static_cast<UINT>(w);
            outH = static_cast<UINT>(h);
        }
    }

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.Put())) || !stream)
        return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.Put())) || !enc)
        return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(frame.Put(), nullptr)) || !frame) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(outW, outH))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    frame->SetPixelFormat(&pf);
    if (FAILED(frame->WriteSource(src, nullptr))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(enc->Commit())) return false;

    HGLOBAL hMem = nullptr;
    if (SUCCEEDED(GetHGlobalFromStream(stream.Get(), &hMem)) && hMem) {
        SIZE_T sz = GlobalSize(hMem);
        if (sz > 0) {
            void* p = GlobalLock(hMem);
            if (p) {
                outJpeg.resize(sz);
                std::memcpy(outJpeg.data(), p, sz);
                GlobalUnlock(hMem);
            }
        }
    }
    return !outJpeg.empty();
}

bool CheckPasswordControlAtPoint(POINT pt, IUIAutomation* uia, ComPtr<IUIAutomationElement>& outEl) {
    HWND hAtPt = WindowFromPoint(pt);
    if (hAtPt) {
        LONG_PTR style = GetWindowLongPtrW(hAtPt, GWL_STYLE);
        if (style & ES_PASSWORD) return true;
        wchar_t cls[64]{};
        GetClassNameW(hAtPt, cls, 64);
        if (_wcsicmp(cls, L"Credential Dialog Xaml Host") == 0) return true;
    }
    if (!uia) return false;
    if (SUCCEEDED(uia->ElementFromPoint(pt, outEl.Put())) && outEl) {
        BOOL isPwd = FALSE;
        if (SUCCEEDED(outEl->get_CurrentIsPassword(&isPwd)) && isPwd) return true;
        BSTR nameB = nullptr;
        if (SUCCEEDED(outEl->get_CurrentName(&nameB)) && nameB) {
            std::wstring nm(nameB);
            SysFreeString(nameB);
            for (auto& c : nm) c = static_cast<wchar_t>(towlower(c));
            if (nm.find(L"password") != std::wstring::npos || nm.find(L"passcode") != std::wstring::npos) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

ScreenOverlay::ScreenOverlay() = default;

ScreenOverlay::~ScreenOverlay() {
    Shutdown();
}

LRESULT CALLBACK ScreenOverlay::WndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(h, m, wp, lp);
}

bool ScreenOverlay::Init(HINSTANCE hInst) {
    hInst_ = hInst;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProcStatic;
    wc.hInstance = hInst_;
    wc.lpszClassName = L"FluidicOverlayWnd";
    RegisterClassExW(&wc);

    monX_ = GetSystemMetrics(SM_XVIRTUALSCREEN);
    monY_ = GetSystemMetrics(SM_YVIRTUALSCREEN);
    monW_ = std::max(640, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    monH_ = std::max(480, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        wc.lpszClassName, L"FluidicOverlay", WS_POPUP,
        monX_, monY_, monW_, monH_, nullptr, nullptr, hInst_, nullptr);
    if (!hwnd_) return false;

    D2D1_FACTORY_OPTIONS opts{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, opts, d2dFactory_.Put()))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwrite_.Put())))) return false;

    dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-US", fmtTitle_.Put());
    if (!fmtTitle_) {
        dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-US", fmtTitle_.Put());
    }
    dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-US", fmtBody_.Put());
    if (!fmtBody_) {
        dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-US", fmtBody_.Put());
    }
    if (fmtTitle_) fmtTitle_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    if (fmtBody_) fmtBody_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

    ShowWindow(hwnd_, SW_HIDE);
    return true;
}

void ScreenOverlay::Shutdown() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    brush_.Reset();
    dc_.Reset();
    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        if (dibBmp_) DeleteObject(dibBmp_);
        DeleteDC(memDc_);
        memDc_ = nullptr;
        dibBmp_ = nullptr;
        oldBmp_ = nullptr;
    }
    dwrite_.Reset();
    d2dFactory_.Reset();
}

void ScreenOverlay::SetAccentColor(D2D1_COLOR_F accent) {
    accent_ = accent;
}

void ScreenOverlay::SetHandsGlow(bool active) {
    handsGlow_ = active;
    if (active && hwnd_ && !IsWindowVisible(hwnd_)) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    }
}

void ScreenOverlay::ShowLasso(POINT islandAnchorPx, const RECT& targetRectPx,
                              const std::wstring& title, const std::wstring& body,
                              int stepIdx, int stepTotal, int fadeMode, float durationSec) {
    islandAnchorPx_ = islandAnchorPx;
    targetRectPx_ = targetRectPx;
    lassoTitle_ = title;
    lassoBody_ = body;
    lassoStepIdx_ = stepIdx;
    lassoStepTotal_ = stepTotal;
    lassoFadeMode_ = fadeMode;
    lassoActive_ = true;
    lassoRemaining_ = durationSec;
    lassoAnim_ = 0.0f;
    if (hwnd_) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
}

void ScreenOverlay::ShowRedPen(const std::vector<RedPenMark>& marks, float durationSec) {
    redMarks_ = marks;
    redPenRemaining_ = marks.empty() ? 0.0f : durationSec;
    if (!marks.empty() && hwnd_) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
}

void ScreenOverlay::ClearAnnotations() {
    lassoActive_ = false;
    lassoRemaining_ = 0.0f;
    redMarks_.clear();
    redPenRemaining_ = 0.0f;
    if (!HasActiveVisuals() && hwnd_ && IsWindowVisible(hwnd_)) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void ScreenOverlay::ClearAll() {
    handsGlow_ = false;
    handsGlowAlpha_ = 0.0f;
    ClearAnnotations();
}

bool ScreenOverlay::HasActiveVisuals() const {
    return handsGlow_ || handsGlowAlpha_ > 0.02f || lassoActive_ || !redMarks_.empty();
}

bool ScreenOverlay::EnsureRenderSurface(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (physW_ == w && physH_ == h && dc_ && memDc_) return true;

    brush_.Reset();
    dc_.Reset();
    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        if (dibBmp_) DeleteObject(dibBmp_);
        DeleteDC(memDc_);
    }
    memDc_ = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    dibBmp_ = CreateDIBSection(memDc_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dibBmp_) return false;
    oldBmp_ = SelectObject(memDc_, dibBmp_);
    physW_ = w;
    physH_ = h;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f * dpiScale_, 96.0f * dpiScale_);
    if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, dc_.Put())) || !dc_) return false;
    dc_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), brush_.Put());
    return brush_ != nullptr;
}

void ScreenOverlay::Tick(float dtSec, double animSec) {
    animSec_ = animSec;
    if (lassoActive_) {
        lassoAnim_ = std::min(1.0f, lassoAnim_ + dtSec * 3.8f);
        lassoRemaining_ -= dtSec;
        if (lassoRemaining_ <= 0.0f) lassoActive_ = false;
    }
    if (!redMarks_.empty()) {
        redPenRemaining_ -= dtSec;
        if (redPenRemaining_ <= 0.0f) redMarks_.clear();
    }
    float gTgt = handsGlow_ ? 1.0f : 0.0f;
    handsGlowAlpha_ += (gTgt - handsGlowAlpha_) * std::min(1.0f, dtSec * 8.0f);
    if (std::fabs(handsGlowAlpha_ - gTgt) < 0.01f) handsGlowAlpha_ = gTgt;

    if (!HasActiveVisuals()) {
        if (hwnd_ && IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
        return;
    }

    monX_ = GetSystemMetrics(SM_XVIRTUALSCREEN);
    monY_ = GetSystemMetrics(SM_YVIRTUALSCREEN);
    monW_ = std::max(640, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    monH_ = std::max(480, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    UINT dpi = hwnd_ ? GetDpiForWindow(hwnd_) : 96;
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi) / 96.0f);

    if (hwnd_ && !IsWindowVisible(hwnd_)) {
        SetWindowPos(hwnd_, HWND_TOPMOST, monX_, monY_, monW_, monH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    Render();
}

void ScreenOverlay::Render() {
    if (!EnsureRenderSurface(monW_, monH_)) return;
    RECT bindRc{0, 0, physW_, physH_};
    dc_->BindDC(memDc_, &bindRc);
    dc_->BeginDraw();
    dc_->Clear(D2D1::ColorF(0, 0, 0, 0));

    float dipW = static_cast<float>(physW_) / dpiScale_;
    float dipH = static_cast<float>(physH_) / dpiScale_;

    // 1. Hands Rim Glow (primary monitor edges)
    if (handsGlowAlpha_ > 0.02f) {
        float pulse = 0.65f + 0.35f * std::sin(static_cast<float>(animSec_) * 4.5f);
        HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        D2D1_RECT_F mr{
            static_cast<float>(mi.rcMonitor.left - monX_) / dpiScale_ + 2.0f,
            static_cast<float>(mi.rcMonitor.top - monY_) / dpiScale_ + 2.0f,
            static_cast<float>(mi.rcMonitor.right - monX_) / dpiScale_ - 2.0f,
            static_cast<float>(mi.rcMonitor.bottom - monY_) / dpiScale_ - 2.0f
        };
        brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.22f * handsGlowAlpha_ * pulse));
        dc_->DrawRoundedRectangle(D2D1::RoundedRect(mr, 12.0f, 12.0f), brush_.Get(), 7.0f);
        brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.72f * handsGlowAlpha_ * pulse));
        dc_->DrawRoundedRectangle(D2D1::RoundedRect(mr, 12.0f, 12.0f), brush_.Get(), 2.2f);
    }

    // 2. Red Pen Check-My-Work Marks
    if (!redMarks_.empty()) {
        float fade = std::clamp(redPenRemaining_ / 1.5f, 0.0f, 1.0f);
        D2D1_COLOR_F redStroke{0.98f, 0.26f, 0.30f, 0.92f * fade};
        D2D1_COLOR_F redFill{0.98f, 0.22f, 0.28f, 0.12f * fade};
        for (const auto& mk : redMarks_) {
            D2D1_RECT_F r{
                static_cast<float>(mk.rectPx.left - monX_) / dpiScale_,
                static_cast<float>(mk.rectPx.top - monY_) / dpiScale_,
                static_cast<float>(mk.rectPx.right - monX_) / dpiScale_,
                static_cast<float>(mk.rectPx.bottom - monY_) / dpiScale_
            };
            brush_->SetColor(redFill);
            dc_->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), brush_.Get());
            brush_->SetColor(redStroke);
            dc_->DrawRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), brush_.Get(), 2.2f);
            // Hand-drawn red underline wave
            dc_->DrawLine(D2D1::Point2F(r.left, r.bottom + 2.0f), D2D1::Point2F(r.right, r.bottom + 2.0f), brush_.Get(), 2.0f);

            if (!mk.note.empty() && fmtBody_) {
                float bw = std::clamp(static_cast<float>(mk.note.size()) * 6.8f + 22.0f, 120.0f, 270.0f);
                float bx = std::clamp(r.right + 8.0f, 12.0f, dipW - bw - 12.0f);
                if (bx < r.right + 4.0f) bx = std::max(12.0f, r.left - bw - 8.0f);
                float by = std::clamp(r.top, 16.0f, dipH - 36.0f);
                D2D1_RECT_F card{bx, by, bx + bw, by + 28.0f};
                brush_->SetColor(D2D1::ColorF(0.14f, 0.04f, 0.05f, 0.92f * fade));
                dc_->FillRoundedRectangle(D2D1::RoundedRect(card, 8.0f, 8.0f), brush_.Get());
                brush_->SetColor(redStroke);
                dc_->DrawRoundedRectangle(D2D1::RoundedRect(card, 8.0f, 8.0f), brush_.Get(), 1.2f);
                brush_->SetColor(D2D1::ColorF(1.0f, 0.92f, 0.92f, 0.96f * fade));
                D2D1_RECT_F tr{card.left + 8, card.top + 4, card.right - 8, card.bottom - 4};
                dc_->DrawTextW(mk.note.c_str(), static_cast<UINT32>(mk.note.size()), fmtBody_.Get(), tr, brush_.Get());
            }
        }
    }

    // 3. Lasso Thread + Target Highlight + Frosted Explain Bubble
    if (lassoActive_) {
        float fade = std::clamp(lassoRemaining_ / 1.2f, 0.0f, 1.0f) * lassoAnim_;
        float sx = static_cast<float>(islandAnchorPx_.x - monX_) / dpiScale_;
        float sy = static_cast<float>(islandAnchorPx_.y - monY_) / dpiScale_;
        D2D1_RECT_F tr{
            static_cast<float>(targetRectPx_.left - monX_) / dpiScale_,
            static_cast<float>(targetRectPx_.top - monY_) / dpiScale_,
            static_cast<float>(targetRectPx_.right - monX_) / dpiScale_,
            static_cast<float>(targetRectPx_.bottom - monY_) / dpiScale_
        };
        float tx = (tr.left + tr.right) * 0.5f;
        float ty = (tr.top + tr.bottom) * 0.5f;

        if (lassoFadeMode_ == 0) {
            // Luminous Bezier Lasso Thread from Island -> Target
            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(d2dFactory_->CreatePathGeometry(geo.Put())) && SUCCEEDED(geo->Open(sink.Put()))) {
                float midY = (sy + ty) * 0.5f + 40.0f;
                float ex = sx + (tx - sx) * lassoAnim_;
                float ey = sy + (ty - sy) * lassoAnim_;
                sink->BeginFigure(D2D1::Point2F(sx, sy), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(sx + (tx - sx) * 0.18f, midY),
                    D2D1::Point2F(tx - (tx - sx) * 0.18f, std::min(ty, midY)),
                    D2D1::Point2F(ex, ey)));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.25f * fade));
                dc_->DrawGeometry(geo.Get(), brush_.Get(), 6.0f);
                brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f * fade));
                dc_->DrawGeometry(geo.Get(), brush_.Get(), 2.0f);
            }
        }

        // Pulsing Target Ring / Box (shown in Mode 0 and Mode 1)
        if (lassoFadeMode_ <= 1) {
            float pulse = 1.0f + 0.10f * std::sin(static_cast<float>(animSec_) * 5.0f);
            D2D1_RECT_F ring{tr.left - 4 * pulse, tr.top - 4 * pulse, tr.right + 4 * pulse, tr.bottom + 4 * pulse};
            brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.22f * fade));
            dc_->FillRoundedRectangle(D2D1::RoundedRect(ring, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f * fade));
            dc_->DrawRoundedRectangle(D2D1::RoundedRect(ring, 8.0f, 8.0f), brush_.Get(), 2.0f);
        }

        // Glass Explain Bubble (Mode 0 = full explain, Mode 1 = compact hint)
        if (lassoFadeMode_ <= 1 && !lassoBody_.empty()) {
            float bw = (lassoFadeMode_ == 0) ? 290.0f : 210.0f;
            float bh = (lassoFadeMode_ == 0) ? 94.0f : 50.0f;
            float bx = std::clamp(tr.right + 14.0f, 14.0f, dipW - bw - 14.0f);
            if (bx < tr.right + 6.0f && tr.left > bw + 28.0f) bx = tr.left - bw - 14.0f;
            float by = std::clamp(tr.top - 8.0f, 48.0f, dipH - bh - 18.0f);
            D2D1_RECT_F card{bx, by, bx + bw, by + bh};
            brush_->SetColor(D2D1::ColorF(0.05f, 0.07f, 0.12f, 0.94f * fade));
            dc_->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.72f * fade));
            dc_->DrawRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get(), 1.3f);

            std::wstring hdr = lassoTitle_.empty() ? L"POINT & EXPLAIN" : lassoTitle_;
            if (lassoStepTotal_ > 0) {
                hdr = L"STEP " + std::to_wstring(lassoStepIdx_ + 1) + L"/" + std::to_wstring(lassoStepTotal_) + L" · " + hdr;
            } else if (lassoFadeMode_ == 1) {
                hdr = L"HINT · " + hdr;
            }
            if (fmtTitle_) {
                brush_->SetColor(D2D1::ColorF(accent_.r, accent_.g, accent_.b, 0.98f * fade));
                dc_->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), fmtTitle_.Get(),
                               {card.left + 12, card.top + 8, card.right - 12, card.top + 26}, brush_.Get());
            }
            if (fmtBody_) {
                brush_->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.95f * fade));
                dc_->DrawTextW(lassoBody_.c_str(), static_cast<UINT32>(lassoBody_.size()), fmtBody_.Get(),
                               {card.left + 12, card.top + 26, card.right - 12, card.bottom - 8}, brush_.Get());
            }
        }
    }

    dc_->EndDraw();

    POINT ptDst{monX_, monY_};
    POINT ptSrc{0, 0};
    SIZE sz{physW_, physH_};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &sz, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
}

bool ScreenOverlay::CaptureRectToJpeg(const RECT& rc, std::vector<uint8_t>& outJpeg, int maxWidthPx) {
    outJpeg.clear();
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 4 || h <= 4) return false;
    HDC scrDc = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(scrDc);
    HBITMAP bmp = CreateCompatibleBitmap(scrDc, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = BitBlt(mem, 0, 0, w, h, scrDc, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, scrDc);
    if (ok) EncodeHbitmapToJpeg(bmp, w, h, outJpeg, maxWidthPx);
    DeleteObject(bmp);
    return !outJpeg.empty();
}

bool ScreenOverlay::InspectAndCapturePoint(POINT cursorPx, HWND excludeIsland, PointInspection& out) {
    out = PointInspection{};
    out.cursorPx = cursorPx;

    ComPtr<IUIAutomation> uia;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.Put()));

    ComPtr<IUIAutomationElement> el;
    if (CheckPasswordControlAtPoint(cursorPx, uia.Get(), el)) {
        out.blockedPassword = true;
        return false;
    }

    out.targetRectPx = {cursorPx.x - 42, cursorPx.y - 22, cursorPx.x + 42, cursorPx.y + 22};
    if (el) {
        BSTR nb = nullptr;
        if (SUCCEEDED(el->get_CurrentName(&nb)) && nb) {
            out.elementName = nb;
            SysFreeString(nb);
        }
        RECT br{};
        if (SUCCEEDED(el->get_CurrentBoundingRectangle(&br)) &&
            br.right > br.left && br.bottom > br.top &&
            (br.right - br.left) < 900 && (br.bottom - br.top) < 600) {
            out.targetRectPx = br;
        }
    }

    HWND hAtPt = WindowFromPoint(cursorPx);
    HWND root = hAtPt ? GetAncestor(hAtPt, GA_ROOT) : GetForegroundWindow();
    if (root) {
        wchar_t wt[256]{};
        GetWindowTextW(root, wt, 255);
        out.appTitle = wt;
    }

    HMONITOR mon = MonitorFromPoint(cursorPx, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    int capW = std::min<int>(1024, mi.rcMonitor.right - mi.rcMonitor.left);
    int capH = std::min<int>(640, mi.rcMonitor.bottom - mi.rcMonitor.top);
    int left = std::clamp(static_cast<int>(cursorPx.x) - capW / 2, static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - capW);
    int top = std::clamp(static_cast<int>(cursorPx.y) - capH / 2, static_cast<int>(mi.rcMonitor.top), static_cast<int>(mi.rcMonitor.bottom) - capH);
    out.captureRectPx = {left, top, left + capW, top + capH};

    bool wasOverlayVis = hwnd_ && IsWindowVisible(hwnd_);
    if (wasOverlayVis) ShowWindow(hwnd_, SW_HIDE);
    // Exclude FluidicIsland momentarily from screen capture without flicker if possible
    if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_EXCLUDEFROMCAPTURE);

    out.ok = CaptureRectToJpeg(out.captureRectPx, out.jpegBytes);

    if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_NONE);
    if (wasOverlayVis) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    return out.ok;
}

bool ScreenOverlay::CaptureForegroundJpeg(HWND excludeIsland, std::vector<uint8_t>& outJpeg, RECT& outRectPx, bool& outBlockedPassword) {
    outBlockedPassword = false;
    HWND fg = GetForegroundWindow();
    if (fg && fg != excludeIsland) {
        GetWindowRect(fg, &outRectPx);
    } else {
        HMONITOR mon = MonitorFromWindow(excludeIsland ? excludeIsland : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        outRectPx = mi.rcMonitor;
    }

    ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.Put()))) && uia) {
        ComPtr<IUIAutomationElement> foc;
        if (SUCCEEDED(uia->GetFocusedElement(foc.Put())) && foc) {
            BOOL isPwd = FALSE;
            if (SUCCEEDED(foc->get_CurrentIsPassword(&isPwd)) && isPwd) {
                outBlockedPassword = true;
                return false;
            }
        }
    }

    if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_EXCLUDEFROMCAPTURE);
    bool wasOv = hwnd_ && IsWindowVisible(hwnd_);
    if (wasOv) ShowWindow(hwnd_, SW_HIDE);

    bool ok = CaptureRectToJpeg(outRectPx, outJpeg);

    if (wasOv) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_NONE);
    return ok;
}

bool ScreenOverlay::CaptureScreenForAssistant(HWND excludeIsland, ScreenContextSnapshot& out) {
    out = ScreenContextSnapshot{};
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    auto isOwnOrDesktop = [&](HWND h) {
        if (!h) return true;
        if (h == excludeIsland || h == hwnd_) return true;
        wchar_t cls[96]{};
        GetClassNameW(h, cls, 95);
        return _wcsicmp(cls, L"FluidicIslandStageWnd") == 0 ||
               _wcsicmp(cls, L"FluidicOverlayWnd") == 0 ||
               _wcsicmp(cls, L"FluidicWallDockWnd") == 0 ||
               _wcsicmp(cls, L"FluidicWallDesktopHostWnd") == 0 ||
               _wcsicmp(cls, L"FluidicWallQuickWnd") == 0 ||
               _wcsicmp(cls, L"FluidicWallPreviewWnd") == 0 ||
               _wcsicmp(cls, L"Progman") == 0 ||
               _wcsicmp(cls, L"WorkerW") == 0 ||
               _wcsicmp(cls, L"Shell_TrayWnd") == 0;
    };

    HWND target = GetForegroundWindow();
    if (isOwnOrDesktop(target)) {
        struct Ctx { HWND ex; HWND ov; HWND found; } ctx{excludeIsland, hwnd_, nullptr};
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
            auto* c = reinterpret_cast<Ctx*>(lp);
            if (h == c->ex || h == c->ov) return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, 95);
            if (_wcsicmp(cls, L"FluidicIslandStageWnd") == 0 || _wcsicmp(cls, L"FluidicOverlayWnd") == 0 ||
                _wcsicmp(cls, L"FluidicWallDockWnd") == 0 || _wcsicmp(cls, L"FluidicWallDesktopHostWnd") == 0 ||
                _wcsicmp(cls, L"FluidicWallQuickWnd") == 0 || _wcsicmp(cls, L"FluidicWallPreviewWnd") == 0 ||
                _wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 || _wcsicmp(cls, L"Shell_TrayWnd") == 0)
                return TRUE;
            RECT r{};
            if (!GetWindowRect(h, &r) || (r.right - r.left) < 160 || (r.bottom - r.top) < 120) return TRUE;
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;
            c->found = h;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&ctx));
        target = ctx.found;
    }

    out.targetWindow = target;
    if (target) {
        wchar_t wt[256]{};
        GetWindowTextW(target, wt, 255);
        out.windowTitle = wt;
        GetWindowRect(target, &out.rectPx);
        HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            out.rectPx.left   = std::max(out.rectPx.left, mi.rcMonitor.left);
            out.rectPx.top    = std::max(out.rectPx.top, mi.rcMonitor.top);
            out.rectPx.right  = std::min(out.rectPx.right, mi.rcMonitor.right);
            out.rectPx.bottom = std::min(out.rectPx.bottom, mi.rcMonitor.bottom);
        }
    } else {
        HMONITOR mon = MonitorFromWindow(excludeIsland ? excludeIsland : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        out.rectPx = mi.rcMonitor;
    }

    ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.Put()))) && uia) {
        ComPtr<IUIAutomationElement> foc;
        if (SUCCEEDED(uia->GetFocusedElement(foc.Put())) && foc) {
            BOOL isPwd = FALSE;
            if (SUCCEEDED(foc->get_CurrentIsPassword(&isPwd)) && isPwd) {
                out.blockedPassword = true;
            }
        }

        // Fast bounded UIA walk for clickable/editable controls on target window (<40ms)
        if (target && !out.blockedPassword) {
            ComPtr<IUIAutomationElement> rootEl;
            ComPtr<IUIAutomationTreeWalker> walker;
            if (SUCCEEDED(uia->ElementFromHandle(target, rootEl.Put())) && rootEl &&
                SUCCEEDED(uia->get_ControlViewWalker(walker.Put())) && walker) {
                int visited = 0;
                int collected = 0;
                ULONGLONG t0 = GetTickCount64();
                auto typeLabel = [](CONTROLTYPEID ct) -> const wchar_t* {
                    switch (ct) {
                    case UIA_ButtonControlTypeId:      return L"Button";
                    case UIA_HyperlinkControlTypeId:   return L"Link";
                    case UIA_MenuItemControlTypeId:    return L"MenuItem";
                    case UIA_TabItemControlTypeId:     return L"Tab";
                    case UIA_EditControlTypeId:        return L"Edit";
                    case UIA_ComboBoxControlTypeId:    return L"Combo";
                    case UIA_CheckBoxControlTypeId:    return L"Check";
                    case UIA_RadioButtonControlTypeId: return L"Radio";
                    case UIA_ListItemControlTypeId:    return L"Item";
                    case UIA_TreeItemControlTypeId:    return L"TreeItem";
                    case UIA_SliderControlTypeId:      return L"Slider";
                    default: return nullptr;
                    }
                };
                std::function<void(IUIAutomationElement*, int)> dfs = [&](IUIAutomationElement* node, int depth) {
                    if (!node || depth > 14 || visited >= 650 || collected >= 55 || (GetTickCount64() - t0) > 75ULL) return;
                    visited++;

                    CONTROLTYPEID ct = 0;
                    node->get_CurrentControlType(&ct);
                    const wchar_t* tl = typeLabel(ct);
                    if (tl) {
                        BOOL offscr = TRUE;
                        node->get_CurrentIsOffscreen(&offscr);
                        RECT br{};
                        if (!offscr && SUCCEEDED(node->get_CurrentBoundingRectangle(&br)) &&
                            br.right > br.left + 8 && br.bottom > br.top + 8 &&
                            br.right >= out.rectPx.left && br.left <= out.rectPx.right &&
                            br.bottom >= out.rectPx.top && br.top <= out.rectPx.bottom) {
                            BSTR nb = nullptr;
                            std::wstring nm;
                            if (SUCCEEDED(node->get_CurrentName(&nb)) && nb) { nm = nb; SysFreeString(nb); }
                            if (!nm.empty()) {
                                if (nm.size() > 42) nm = nm.substr(0, 42) + L"...";
                                for (wchar_t& ch : nm) if (ch == L'\r' || ch == L'\n' || ch == L'|') ch = L' ';
                                LONG cx = (br.left + br.right) / 2;
                                LONG cy = (br.top + br.bottom) / 2;
                                out.controlsSummary += L"- \"" + nm + L"\" | " + tl + L" | " +
                                                       std::to_wstring(cx) + L"," + std::to_wstring(cy) + L"\n";
                                collected++;
                            }
                        }
                    }

                    ComPtr<IUIAutomationElement> child;
                    if (SUCCEEDED(walker->GetFirstChildElement(node, child.Put()))) {
                        while (child && visited < 650 && collected < 55 && (GetTickCount64() - t0) <= 75ULL) {
                            dfs(child.Get(), depth + 1);
                            ComPtr<IUIAutomationElement> next;
                            if (FAILED(walker->GetNextSiblingElement(child.Get(), next.Put()))) break;
                            child = std::move(next);
                        }
                    }
                };
                dfs(rootEl.Get(), 0);
            }
        }
    }

    if (!out.blockedPassword) {
        if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_EXCLUDEFROMCAPTURE);
        bool wasOv = hwnd_ && IsWindowVisible(hwnd_);
        if (wasOv) ShowWindow(hwnd_, SW_HIDE);

        out.ok = CaptureRectToJpeg(out.rectPx, out.jpegBytes, 960);

        if (wasOv) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        if (excludeIsland) SetWindowDisplayAffinity(excludeIsland, WDA_NONE);
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
    return out.ok || !out.controlsSummary.empty();
}

bool ScreenOverlay::FindElementPointByName(HWND targetWin, const std::wstring& queryName, POINT& outCenterPx) {
    outCenterPx = {0, 0};
    if (!targetWin || queryName.empty()) return false;
    std::wstring lowQ = queryName;
    for (auto& c : lowQ) c = static_cast<wchar_t>(towlower(c));

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool found = false;
    int bestScore = 0;

    ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.Put()))) && uia) {
        ComPtr<IUIAutomationElement> rootEl;
        ComPtr<IUIAutomationTreeWalker> walker;
        if (SUCCEEDED(uia->ElementFromHandle(targetWin, rootEl.Put())) && rootEl &&
            SUCCEEDED(uia->get_ControlViewWalker(walker.Put())) && walker) {
            int visited = 0;
            ULONGLONG t0 = GetTickCount64();
            std::function<void(IUIAutomationElement*, int)> dfs = [&](IUIAutomationElement* node, int depth) {
                if (!node || depth > 15 || visited >= 750 || bestScore >= 100 || (GetTickCount64() - t0) > 85ULL) return;
                visited++;
                BOOL offscr = TRUE;
                node->get_CurrentIsOffscreen(&offscr);
                RECT br{};
                if (!offscr && SUCCEEDED(node->get_CurrentBoundingRectangle(&br)) &&
                    br.right > br.left + 6 && br.bottom > br.top + 6) {
                    BSTR nb = nullptr;
                    if (SUCCEEDED(node->get_CurrentName(&nb)) && nb) {
                        std::wstring nm(nb);
                        SysFreeString(nb);
                        std::wstring lowN = nm;
                        for (auto& c : lowN) c = static_cast<wchar_t>(towlower(c));
                        if (!lowN.empty()) {
                            CONTROLTYPEID ct = 0;
                            node->get_CurrentControlType(&ct);
                            bool interactive = (ct == UIA_ButtonControlTypeId || ct == UIA_HyperlinkControlTypeId ||
                                                ct == UIA_MenuItemControlTypeId || ct == UIA_TabItemControlTypeId ||
                                                ct == UIA_EditControlTypeId || ct == UIA_ListItemControlTypeId ||
                                                ct == UIA_TreeItemControlTypeId || ct == UIA_CheckBoxControlTypeId ||
                                                ct == UIA_ComboBoxControlTypeId);
                            int score = 0;
                            if (lowN == lowQ) score = interactive ? 100 : 80;
                            else if (lowN.rfind(lowQ, 0) == 0) score = interactive ? 88 : 65;
                            else if (lowN.find(lowQ) != std::wstring::npos) score = interactive ? 76 : 55;
                            if (score > bestScore) {
                                bestScore = score;
                                outCenterPx.x = (br.left + br.right) / 2;
                                outCenterPx.y = (br.top + br.bottom) / 2;
                                found = true;
                            }
                        }
                    }
                }
                ComPtr<IUIAutomationElement> child;
                if (SUCCEEDED(walker->GetFirstChildElement(node, child.Put()))) {
                    while (child && visited < 750 && bestScore < 100 && (GetTickCount64() - t0) <= 85ULL) {
                        dfs(child.Get(), depth + 1);
                        ComPtr<IUIAutomationElement> next;
                        if (FAILED(walker->GetNextSiblingElement(child.Get(), next.Put()))) break;
                        child = std::move(next);
                    }
                }
            };
            dfs(rootEl.Get(), 0);
        }
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return found;
}

bool ScreenOverlay::IsFocusedElementEditable(bool& outIsPassword, HWND& outFgHwnd) {
    outIsPassword = false;
    outFgHwnd = GetForegroundWindow();
    if (!outFgHwnd) return false;
    wchar_t cls[64]{};
    GetClassNameW(outFgHwnd, cls, 64);
    // Allow terminals / editors / browsers, refuse desktop Progman/WorkerW or empty Explorer shell view
    if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0) return false;

    ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.Put()))) && uia) {
        ComPtr<IUIAutomationElement> foc;
        if (SUCCEEDED(uia->GetFocusedElement(foc.Put())) && foc) {
            BOOL isPwd = FALSE;
            if (SUCCEEDED(foc->get_CurrentIsPassword(&isPwd)) && isPwd) {
                outIsPassword = true;
                return false;
            }
            CONTROLTYPEID ctype = 0;
            foc->get_CurrentControlType(&ctype);
            if (ctype == UIA_EditControlTypeId || ctype == UIA_DocumentControlTypeId) return true;

            ComPtr<IUIAutomationValuePattern> vp;
            if (SUCCEEDED(foc->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(vp.Put()))) && vp) {
                BOOL ro = TRUE;
                vp->get_CurrentIsReadOnly(&ro);
                if (!ro) return true;
            }
            ComPtr<IUIAutomationTextPattern> tp;
            if (SUCCEEDED(foc->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(tp.Put()))) && tp) {
                return true;
            }
            // Reject ListView/TreeView desktop/file explorers safely
            if (ctype == UIA_ListControlTypeId || ctype == UIA_ListItemControlTypeId ||
                ctype == UIA_TreeControlTypeId || ctype == UIA_TreeItemControlTypeId ||
                ctype == UIA_ButtonControlTypeId) {
                return false;
            }
        }
    }
    return (_wcsicmp(cls, L"ConsoleWindowClass") == 0 || _wcsicmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0);
}
