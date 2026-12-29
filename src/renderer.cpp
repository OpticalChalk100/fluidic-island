#include "renderer.hpp"
#include <shobjidl.h>
#include <cstdio>
#include <ctime>
#include <fstream>

static void LogErr(const char* msg, HRESULT hr = S_OK) {
    wchar_t* lad = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &lad)) && lad) {
        std::wstring d = std::wstring(lad) + L"\\FluidicIsland";
        CreateDirectoryW(d.c_str(), nullptr);
        std::ofstream f(WideToUtf8(d + L"\\startup.log"), std::ios::app);
        f << msg << " hr=0x" << std::hex << (uint32_t)hr << "\n";
        CoTaskMemFree(lad);
    }
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

std::wstring FmtTimeMMSS(double sec) {
    int total = std::max(0, static_cast<int>(std::floor(sec + 0.5)));
    int h = total / 3600;
    int m = (total % 3600) / 60;
    int s = total % 60;
    wchar_t buf[32];
    if (h > 0) swprintf_s(buf, L"%d:%02d:%02d", h, m, s);
    else swprintf_s(buf, L"%02d:%02d", m, s);
    return buf;
}

std::wstring FmtNet(double kbps) {
    wchar_t buf[32];
    if (kbps >= 1024.0) swprintf_s(buf, L"%.1f MB/s", kbps / 1024.0);
    else swprintf_s(buf, L"%.0f KB/s", kbps);
    return buf;
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) {
    c.a = std::clamp(a, 0.0f, 1.0f);
    return c;
}

D2D1_COLOR_F LerpCol(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
        a.a + (b.a - a.a) * t);
}

} // namespace

IslandRenderer::IslandRenderer() = default;
IslandRenderer::~IslandRenderer() {
    shelfThumbs_.clear();
    contentLayer_.Reset();
    clipLayer_.Reset();
    mirrorBmp_.Reset();
    dc_.Reset();
    brush_.Reset();
    albumArt_.Reset();
    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        if (dibBmp_) DeleteObject(dibBmp_);
        DeleteDC(memDc_);
    }
}

bool IslandRenderer::Init(HWND hwnd, float dpiScale) {
    hwnd_ = hwnd;
    dpiScale_ = std::max(1.0f, dpiScale);

    D2D1_FACTORY_OPTIONS opts{};
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, d2dFactory_.PutVoid());
    if (FAILED(hr)) { LogErr("D2D1CreateFactory", hr); return false; }

    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.Put()));
    if (FAILED(hr)) { LogErr("DWriteCreateFactory", hr); return false; }

    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic_.Put()));

    auto mkFmt = [&](float sz, DWRITE_FONT_WEIGHT wt, DWRITE_TEXT_ALIGNMENT align, ComPtr<IDWriteTextFormat>& out) {
        dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, wt, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", out.Put());
        if (!out) {
            dwrite_->CreateTextFormat(L"Segoe UI", nullptr, wt, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", out.Put());
        }
        if (out) {
            out->SetTextAlignment(align);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dwrite_->CreateEllipsisTrimmingSign(out.Get(), ell.Put());
            out->SetTrimming(&trim, ell.Get());
        }
    };

    mkFmt(14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmtTitle_);
    mkFmt(12.2f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, fmtBody_);
    mkFmt(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, fmtSmall_);
    mkFmt(23.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmtClock_);
    mkFmt(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, fmtCenter_);
    mkFmt(12.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmtCenterBold_);
    mkFmt(10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmtMicro_);

    return CreateDeviceResources();
}

bool IslandRenderer::CreateDeviceResources() {
    physW_ = static_cast<int>(STAGE_W * dpiScale_);
    physH_ = static_cast<int>(STAGE_H * dpiScale_);

    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        if (dibBmp_) DeleteObject(dibBmp_);
        DeleteDC(memDc_);
        memDc_ = nullptr;
        dibBmp_ = nullptr;
        oldBmp_ = nullptr;
    }

    HDC screenDc = GetDC(nullptr);
    memDc_ = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = physW_;
    bmi.bmiHeader.biHeight = -physH_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    dibBmp_ = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!memDc_ || !dibBmp_) { LogErr("CreateDIBSection failed"); return false; }
    oldBmp_ = SelectObject(memDc_, dibBmp_);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f * dpiScale_, 96.0f * dpiScale_,
        D2D1_RENDER_TARGET_USAGE_NONE,
        D2D1_FEATURE_LEVEL_DEFAULT);

    contentLayer_.Reset();
    clipLayer_.Reset();
    mirrorBmp_.Reset();
    dc_.Reset();
    HRESULT hr = d2dFactory_->CreateDCRenderTarget(&props, dc_.Put());
    if (FAILED(hr)) { LogErr("CreateDCRenderTarget", hr); return false; }

    RECT bindRc{0, 0, physW_, physH_};
    if (FAILED(hr = dc_->BindDC(memDc_, &bindRc))) { LogErr("BindDC", hr); return false; }

    brush_.Reset();
    dc_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), brush_.Put());
    dc_->CreateLayer(nullptr, clipLayer_.Put());
    dc_->CreateLayer(nullptr, contentLayer_.Put());
    cachedArtVer_ = 0;
    albumArt_.Reset();
    shelfThumbs_.clear();
    hasArtAccent_ = false;
    cachedMirrorVer_ = 0;
    mirrorBmpW_ = 0;
    mirrorBmpH_ = 0;
    return true;
}

void IslandRenderer::ResizeDpi(float dpiScale) {
    if (std::fabs(dpiScale - dpiScale_) < 0.01f) return;
    dpiScale_ = std::max(1.0f, dpiScale);
    CreateDeviceResources();
}

void IslandRenderer::UpdateAlbumArt(const MediaInfo& media) {
    if (!media.hasSession) {
        if (albumArt_ || hasArtAccent_ || cachedArtVer_ != 0) {
            albumArt_.Reset();
            hasArtAccent_ = false;
            cachedArtVer_ = 0;
        }
        return;
    }
    if (!media.isMusic && hasArtAccent_) {
        hasArtAccent_ = false;
    }
    if (media.artVersion == cachedArtVer_) return;
    cachedArtVer_ = media.artVersion;
    albumArt_.Reset();
    hasArtAccent_ = false;
    if (media.artBytes.empty() || !wic_ || !dc_) return;

    ComPtr<IWICStream> stream;
    if (FAILED(wic_->CreateStream(stream.Put()))) return;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(media.artBytes.data()),
                                            static_cast<DWORD>(media.artBytes.size())))) return;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic_->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, dec.Put()))) return;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.Put()))) return;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic_->CreateFormatConverter(conv.Put()))) return;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return;

    dc_->CreateBitmapFromWicBitmap(conv.Get(), nullptr, albumArt_.Put());
    if (!media.isMusic) return;

    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(wic_->CreateBitmapScaler(scaler.Put())) &&
        SUCCEEDED(scaler->Initialize(conv.Get(), 16, 16, WICBitmapInterpolationModeFant))) {
        uint8_t px[16 * 16 * 4]{};
        if (SUCCEEDED(scaler->CopyPixels(nullptr, 16 * 4, sizeof(px), px))) {
            double sumR = 0.0, sumG = 0.0, sumB = 0.0, totalW = 0.0;
            for (int i = 0; i < 256; i++) {
                float b = px[i * 4 + 0] / 255.0f;
                float g = px[i * 4 + 1] / 255.0f;
                float r = px[i * 4 + 2] / 255.0f;
                float a = px[i * 4 + 3] / 255.0f;
                if (a < 0.25f) continue;
                r = std::min(1.0f, r / a);
                g = std::min(1.0f, g / a);
                b = std::min(1.0f, b / a);
                float mx = std::max({r, g, b});
                float mn = std::min({r, g, b});
                float sat = mx - mn;
                float lum = 0.299f * r + 0.587f * g + 0.114f * b;
                float w = (0.15f + sat * 3.0f) * ((lum > 0.14f && lum < 0.90f) ? 1.0f : 0.30f);
                sumR += r * w; sumG += g * w; sumB += b * w; totalW += w;
            }
            if (totalW > 0.01) {
                float ar = static_cast<float>(sumR / totalW);
                float ag = static_cast<float>(sumG / totalW);
                float ab = static_cast<float>(sumB / totalW);
                float mx = std::max({ar, ag, ab});
                float mn = std::min({ar, ag, ab});
                // Always derive *some* accent from the cover art. Strongly saturated
                // covers get boosted; low-saturation/monochrome covers still produce
                // a usable average color so the island can match the song cover.
                if (mx - mn > 0.08f) {
                    if (mx < 0.72f && mx > 0.05f) {
                        float boost = 0.78f / mx;
                        ar = std::min(1.0f, ar * boost);
                        ag = std::min(1.0f, ag * boost);
                        ab = std::min(1.0f, ab * boost);
                    }
                }
                artAccent_ = D2D1::ColorF(ar, ag, ab, 1.0f);
                hasArtAccent_ = true;
            }
        }
    }
}

void IslandRenderer::UpdateMirrorBitmap(const RenderModel& m) {
    if (!m.mirrorActive || !m.mirrorBgra || m.mirrorBgra->empty() || m.mirrorW <= 0 || m.mirrorH <= 0 || !dc_) return;
    if (m.mirrorVer == cachedMirrorVer_ && mirrorBmp_) return;
    cachedMirrorVer_ = m.mirrorVer;
    if (!mirrorBmp_ || mirrorBmpW_ != m.mirrorW || mirrorBmpH_ != m.mirrorH) {
        mirrorBmp_.Reset();
        mirrorBmpW_ = m.mirrorW;
        mirrorBmpH_ = m.mirrorH;
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        dc_->CreateBitmap(D2D1::SizeU(m.mirrorW, m.mirrorH), m.mirrorBgra->data(), m.mirrorW * 4, &bp, mirrorBmp_.Put());
    } else {
        D2D1_RECT_U rc{0, 0, static_cast<UINT32>(m.mirrorW), static_cast<UINT32>(m.mirrorH)};
        mirrorBmp_->CopyFromMemory(&rc, m.mirrorBgra->data(), m.mirrorW * 4);
    }
}

ID2D1Bitmap* IslandRenderer::GetShelfThumbBitmap(const std::wstring& path) {
    auto it = shelfThumbs_.find(path);
    if (it != shelfThumbs_.end()) return it->second.Get();
    if (!dc_ || !wic_ || path.empty()) return nullptr;
    if (shelfThumbs_.size() > 36) shelfThumbs_.clear();

    ComPtr<ID2D1Bitmap> res;
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.Put())))) {
        ComPtr<IShellItemImageFactory> factory;
        if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(factory.Put())))) {
            HBITMAP hbmp = nullptr;
            SIZE sz{48, 48};
            if (FAILED(factory->GetImage(sz, SIIGBF_RESIZETOFIT | SIIGBF_THUMBNAILONLY, &hbmp))) {
                factory->GetImage(sz, SIIGBF_RESIZETOFIT | SIIGBF_ICONONLY, &hbmp);
            }
            if (hbmp) {
                ComPtr<IWICBitmap> wicBmp;
                if (SUCCEEDED(wic_->CreateBitmapFromHBITMAP(hbmp, nullptr, WICBitmapUsePremultipliedAlpha, wicBmp.Put()))) {
                    ComPtr<IWICFormatConverter> conv;
                    if (SUCCEEDED(wic_->CreateFormatConverter(conv.Put())) &&
                        SUCCEEDED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        dc_->CreateBitmapFromWicBitmap(conv.Get(), nullptr, res.Put());
                    }
                }
                DeleteObject(hbmp);
            }
        }
    }
    ID2D1Bitmap* raw = res.Get();
    shelfThumbs_.emplace(path, std::move(res));
    return raw;
}

ThemePalette IslandRenderer::GetPalette(int themeIdx) const {
    switch (themeIdx) {
        case 1:
            return {
                L"Solid Black", false, false,
                D2D1::ColorF(0.01f, 0.01f, 0.015f, 0.985f),
                D2D1::ColorF(0.02f, 0.02f, 0.03f, 0.985f),
                D2D1::ColorF(0.03f, 0.035f, 0.05f, 0.985f),
                D2D1::ColorF(0.42f, 0.68f, 1.00f, 1.0f),
                D2D1::ColorF(0.32f, 0.56f, 0.98f, 0.24f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
                D2D1::ColorF(0.98f, 0.98f, 1.0f, 0.97f),
                D2D1::ColorF(0.86f, 0.89f, 0.96f, 0.72f),
                D2D1::ColorF(0.75f, 0.80f, 0.90f, 0.50f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 2:
            return {
                L"Candy Glass", false, true,
                D2D1::ColorF(0.14f, 0.09f, 0.20f, 0.83f),
                D2D1::ColorF(0.09f, 0.10f, 0.19f, 0.86f),
                D2D1::ColorF(0.07f, 0.08f, 0.15f, 0.90f),
                D2D1::ColorF(1.00f, 0.50f, 0.74f, 1.0f),
                D2D1::ColorF(0.45f, 0.82f, 1.00f, 0.25f),
                D2D1::ColorF(1.0f, 0.88f, 0.96f, 0.42f),
                D2D1::ColorF(0.65f, 0.85f, 1.0f, 0.18f),
                D2D1::ColorF(1.0f, 0.92f, 1.0f, 0.16f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f),
                D2D1::ColorF(1.0f, 0.90f, 0.98f, 0.16f),
                D2D1::ColorF(1.0f, 0.98f, 1.0f, 0.98f),
                D2D1::ColorF(0.94f, 0.89f, 0.98f, 0.76f),
                D2D1::ColorF(0.86f, 0.80f, 0.94f, 0.54f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 3:
            return {
                L"Light Glass", true, true,
                D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.89f),
                D2D1::ColorF(0.92f, 0.94f, 0.97f, 0.91f),
                D2D1::ColorF(0.87f, 0.90f, 0.95f, 0.93f),
                D2D1::ColorF(0.04f, 0.48f, 0.98f, 1.0f),
                D2D1::ColorF(0.22f, 0.62f, 1.00f, 0.18f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f),
                D2D1::ColorF(0.05f, 0.08f, 0.16f, 0.18f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.52f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f),
                D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.09f),
                D2D1::ColorF(0.06f, 0.08f, 0.13f, 0.95f),
                D2D1::ColorF(0.16f, 0.20f, 0.28f, 0.74f),
                D2D1::ColorF(0.26f, 0.30f, 0.38f, 0.56f),
                D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.12f),
                D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.06f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f),
                D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.07f),
                D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.14f),
                D2D1::ColorF(0.08f, 0.62f, 0.34f, 0.95f),
                D2D1::ColorF(0.46f, 0.24f, 0.82f, 0.95f)
            };
        case 4:
            return {
                L"Graphite", false, false,
                D2D1::ColorF(0.15f, 0.16f, 0.19f, 0.95f),
                D2D1::ColorF(0.11f, 0.12f, 0.14f, 0.96f),
                D2D1::ColorF(0.08f, 0.09f, 0.11f, 0.97f),
                D2D1::ColorF(1.00f, 0.71f, 0.25f, 1.0f),
                D2D1::ColorF(1.00f, 0.65f, 0.20f, 0.20f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.26f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f),
                D2D1::ColorF(0.97f, 0.97f, 0.98f, 0.96f),
                D2D1::ColorF(0.86f, 0.86f, 0.89f, 0.72f),
                D2D1::ColorF(0.75f, 0.76f, 0.80f, 0.52f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 5: // Cyberpunk
            return {
                L"Cyberpunk", false, true,
                D2D1::ColorF(0.05f, 0.02f, 0.08f, 0.88f),
                D2D1::ColorF(0.02f, 0.01f, 0.05f, 0.92f),
                D2D1::ColorF(0.01f, 0.005f, 0.03f, 0.95f),
                D2D1::ColorF(1.00f, 0.10f, 0.70f, 1.0f), // Hot pink
                D2D1::ColorF(1.00f, 0.05f, 0.50f, 0.30f),
                D2D1::ColorF(0.00f, 1.00f, 0.80f, 0.60f), // Cyan
                D2D1::ColorF(1.00f, 0.90f, 0.10f, 0.20f),
                D2D1::ColorF(1.00f, 0.05f, 0.60f, 0.30f),
                D2D1::ColorF(0.00f, 0.90f, 1.00f, 0.15f),
                D2D1::ColorF(1.00f, 0.10f, 0.50f, 0.18f),
                D2D1::ColorF(1.00f, 0.10f, 0.65f, 0.28f),
                D2D1::ColorF(0.98f, 0.90f, 1.00f, 0.96f),
                D2D1::ColorF(1.00f, 0.40f, 0.80f, 0.80f),
                D2D1::ColorF(0.80f, 0.20f, 0.60f, 0.60f),
                D2D1::ColorF(1.00f, 0.05f, 0.60f, 0.15f),
                D2D1::ColorF(0.00f, 1.00f, 0.80f, 0.08f),
                D2D1::ColorF(1.00f, 0.10f, 0.65f, 0.24f),
                D2D1::ColorF(1.00f, 0.05f, 0.60f, 0.16f),
                D2D1::ColorF(1.00f, 0.15f, 0.70f, 0.28f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 6: // Minimal
            return {
                L"Minimal", false, false,
                D2D1::ColorF(0.08f, 0.08f, 0.09f, 0.95f),
                D2D1::ColorF(0.10f, 0.10f, 0.11f, 0.96f),
                D2D1::ColorF(0.12f, 0.12f, 0.13f, 0.97f),
                D2D1::ColorF(0.50f, 0.50f, 0.55f, 1.0f), // Medium gray
                D2D1::ColorF(0.35f, 0.35f, 0.40f, 0.25f),
                D2D1::ColorF(0.85f, 0.85f, 0.87f, 0.30f),
                D2D1::ColorF(0.90f, 0.90f, 0.92f, 0.10f),
                D2D1::ColorF(0.35f, 0.35f, 0.40f, 0.20f),
                D2D1::ColorF(0.50f, 0.50f, 0.55f, 0.15f),
                D2D1::ColorF(0.60f, 0.60f, 0.65f, 0.10f),
                D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.16f),
                D2D1::ColorF(0.95f, 0.95f, 0.96f, 0.98f),
                D2D1::ColorF(0.80f, 0.80f, 0.82f, 0.80f),
                D2D1::ColorF(0.65f, 0.65f, 0.68f, 0.55f),
                D2D1::ColorF(0.45f, 0.45f, 0.50f, 0.18f),
                D2D1::ColorF(0.15f, 0.15f, 0.18f, 0.08f),
                D2D1::ColorF(0.70f, 0.70f, 0.75f, 0.20f),
                D2D1::ColorF(0.40f, 0.40f, 0.45f, 0.16f),
                D2D1::ColorF(0.55f, 0.55f, 0.60f, 0.26f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 7: // Pastel
            return {
                L"Pastel", true, true,
                D2D1::ColorF(0.98f, 0.95f, 0.97f, 0.88f),
                D2D1::ColorF(0.95f, 0.92f, 0.94f, 0.91f),
                D2D1::ColorF(0.92f, 0.89f, 0.91f, 0.94f),
                D2D1::ColorF(0.86f, 0.48f, 0.74f, 1.0f), // Soft pink
                D2D1::ColorF(0.85f, 0.60f, 0.75f, 0.30f),
                D2D1::ColorF(0.65f, 0.85f, 0.95f, 0.40f), // Soft blue
                D2D1::ColorF(0.85f, 0.95f, 0.85f, 0.25f), // Soft green
                D2D1::ColorF(0.75f, 0.80f, 0.90f, 0.30f),
                D2D1::ColorF(0.80f, 0.95f, 0.80f, 0.20f),
                D2D1::ColorF(0.95f, 0.85f, 0.90f, 0.15f),
                D2D1::ColorF(0.85f, 0.60f, 0.78f, 0.28f),
                D2D1::ColorF(0.22f, 0.18f, 0.28f, 0.96f),
                D2D1::ColorF(0.40f, 0.35f, 0.46f, 0.76f),
                D2D1::ColorF(0.45f, 0.40f, 0.50f, 0.55f),
                D2D1::ColorF(0.95f, 0.65f, 0.80f, 0.20f),
                D2D1::ColorF(0.60f, 0.80f, 0.90f, 0.12f),
                D2D1::ColorF(0.90f, 0.72f, 0.84f, 0.34f),
                D2D1::ColorF(0.80f, 0.90f, 0.75f, 0.18f),
                D2D1::ColorF(0.80f, 0.90f, 0.75f, 0.30f),
                D2D1::ColorF(0.08f, 0.62f, 0.34f, 0.95f),
                D2D1::ColorF(0.46f, 0.24f, 0.82f, 0.95f)
            };
        case 8: // Neon
            return {
                L"Neon", false, true,
                D2D1::ColorF(0.02f, 0.01f, 0.05f, 0.90f),
                D2D1::ColorF(0.01f, 0.005f, 0.03f, 0.93f),
                D2D1::ColorF(0.005f, 0.002f, 0.02f, 0.96f),
                D2D1::ColorF(0.00f, 1.00f, 0.50f, 1.0f), // Neon green
                D2D1::ColorF(0.00f, 0.80f, 0.40f, 0.35f),
                D2D1::ColorF(1.00f, 0.00f, 1.00f, 0.50f), // Magenta
                D2D1::ColorF(1.00f, 0.00f, 1.00f, 0.25f),
                D2D1::ColorF(0.00f, 1.00f, 1.00f, 0.30f), // Cyan
                D2D1::ColorF(1.00f, 1.00f, 0.00f, 0.12f),
                D2D1::ColorF(1.00f, 0.40f, 0.00f, 0.15f),
                D2D1::ColorF(0.00f, 1.00f, 0.65f, 0.28f),
                D2D1::ColorF(0.95f, 0.98f, 1.00f, 0.96f),
                D2D1::ColorF(0.50f, 1.00f, 0.70f, 0.80f),
                D2D1::ColorF(0.80f, 0.00f, 0.80f, 0.60f),
                D2D1::ColorF(0.00f, 0.90f, 0.45f, 0.20f),
                D2D1::ColorF(0.00f, 1.00f, 1.00f, 0.10f),
                D2D1::ColorF(0.00f, 0.95f, 0.55f, 0.24f),
                D2D1::ColorF(1.00f, 0.00f, 1.00f, 0.16f),
                D2D1::ColorF(1.00f, 0.00f, 1.00f, 0.28f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 9: // Monochrome
            return {
                L"Monochrome", false, false,
                D2D1::ColorF(0.10f, 0.10f, 0.10f, 0.95f),
                D2D1::ColorF(0.15f, 0.15f, 0.15f, 0.96f),
                D2D1::ColorF(0.20f, 0.20f, 0.20f, 0.97f),
                D2D1::ColorF(0.75f, 0.75f, 0.75f, 1.0f), // White-gray
                D2D1::ColorF(0.55f, 0.55f, 0.55f, 0.25f),
                D2D1::ColorF(0.90f, 0.90f, 0.90f, 0.30f),
                D2D1::ColorF(0.95f, 0.95f, 0.95f, 0.10f),
                D2D1::ColorF(0.55f, 0.55f, 0.55f, 0.20f),
                D2D1::ColorF(0.75f, 0.75f, 0.75f, 0.14f),
                D2D1::ColorF(0.85f, 0.85f, 0.85f, 0.18f),
                D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.20f),
                D2D1::ColorF(0.98f, 0.98f, 0.98f, 0.98f),
                D2D1::ColorF(0.85f, 0.85f, 0.85f, 0.80f),
                D2D1::ColorF(0.70f, 0.70f, 0.70f, 0.55f),
                D2D1::ColorF(0.50f, 0.50f, 0.50f, 0.18f),
                D2D1::ColorF(0.25f, 0.25f, 0.25f, 0.08f),
                D2D1::ColorF(0.75f, 0.75f, 0.75f, 0.22f),
                D2D1::ColorF(0.60f, 0.60f, 0.60f, 0.16f),
                D2D1::ColorF(0.75f, 0.75f, 0.75f, 0.26f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        case 10: // Nature
            return {
                L"Nature", false, true,
                D2D1::ColorF(0.10f, 0.16f, 0.10f, 0.88f),
                D2D1::ColorF(0.08f, 0.13f, 0.07f, 0.91f),
                D2D1::ColorF(0.06f, 0.10f, 0.05f, 0.94f),
                D2D1::ColorF(0.36f, 0.78f, 0.42f, 1.0f), // Forest green
                D2D1::ColorF(0.25f, 0.55f, 0.30f, 0.30f),
                D2D1::ColorF(0.45f, 0.80f, 0.52f, 0.45f), // Sage
                D2D1::ColorF(0.85f, 0.75f, 0.45f, 0.22f), // Warm sand
                D2D1::ColorF(0.25f, 0.50f, 0.35f, 0.24f),
                D2D1::ColorF(0.45f, 0.65f, 0.40f, 0.14f),
                D2D1::ColorF(0.60f, 0.80f, 0.50f, 0.18f),
                D2D1::ColorF(0.38f, 0.70f, 0.40f, 0.28f),
                D2D1::ColorF(0.92f, 0.98f, 0.92f, 0.96f),
                D2D1::ColorF(0.76f, 0.90f, 0.76f, 0.78f),
                D2D1::ColorF(0.62f, 0.76f, 0.62f, 0.58f),
                D2D1::ColorF(0.25f, 0.55f, 0.30f, 0.20f),
                D2D1::ColorF(0.50f, 0.70f, 0.40f, 0.10f),
                D2D1::ColorF(0.36f, 0.74f, 0.42f, 0.24f),
                D2D1::ColorF(0.55f, 0.75f, 0.45f, 0.16f),
                D2D1::ColorF(0.55f, 0.75f, 0.45f, 0.26f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
        default:
            return {
                L"Liquid Glass", false, true,
                D2D1::ColorF(0.11f, 0.14f, 0.20f, 0.82f),
                D2D1::ColorF(0.07f, 0.09f, 0.14f, 0.86f),
                D2D1::ColorF(0.05f, 0.06f, 0.10f, 0.90f),
                D2D1::ColorF(0.35f, 0.80f, 1.00f, 1.0f),
                D2D1::ColorF(0.28f, 0.68f, 1.00f, 0.24f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.44f),
                D2D1::ColorF(0.70f, 0.86f, 1.0f, 0.15f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.068f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.125f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f),
                D2D1::ColorF(0.86f, 0.90f, 0.97f, 0.74f),
                D2D1::ColorF(0.76f, 0.82f, 0.92f, 0.54f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f),
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f),
                D2D1::ColorF(0.26f, 0.90f, 0.56f, 0.95f),
                D2D1::ColorF(0.68f, 0.45f, 1.00f, 0.95f)
            };
    }
}

ThemePalette IslandRenderer::ResolvePalette(const RenderModel& m) const {
    ThemePalette pal = GetPalette(m.settings.themeIndex);

    // FluidicWall theme takes highest priority — always match FluidicWall's taskbar theme & keep vibrant glass glow
    if (m.hasFluidicWallTheme && m.pulseWallStyle >= 0 && m.pulseWallStyle <= 12) {
        auto boostVibrant = [](D2D1_COLOR_F c) {
            float lum = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
            float mx = std::max({c.r, c.g, c.b});
            if (mx > 0.04f && lum < 0.56f) {
                float k = std::min(1.85f, 0.58f / std::max(0.20f, lum));
                c.r = std::min(1.0f, c.r * k);
                c.g = std::min(1.0f, c.g * k);
                c.b = std::min(1.0f, c.b * k);
            }
            lum = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
            if (lum < 0.42f) {
                float lift = std::clamp((0.46f - lum) * 0.45f, 0.06f, 0.18f);
                c = LerpCol(c, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), lift);
            }
            return c;
        };

        if (m.pulseWallStyle == 11) {
            D2D1_COLOR_F p = boostVibrant(m.pulseWallPrim);
            D2D1_COLOR_F s = boostVibrant(m.pulseWallSec);
            if (!pal.isLight) {
                pal.bgTop = D2D1::ColorF(p.r * 0.34f, p.g * 0.34f, p.b * 0.38f, 0.90f);
                pal.bgBot = D2D1::ColorF(s.r * 0.22f, s.g * 0.24f, s.b * 0.28f, 0.92f);
                pal.bgMid = LerpCol(pal.bgTop, pal.bgBot, 0.50f);
                pal.borderTop = WithAlpha(p, 0.96f);
                pal.borderBot = WithAlpha(s, 0.78f);
                pal.accent = p;
                pal.accentGlow = WithAlpha(p, 0.24f);
                pal.cardBg = LerpCol(pal.cardBg, WithAlpha(p, 0.12f), 0.55f);
                pal.cardBorder = LerpCol(pal.cardBorder, WithAlpha(p, 0.36f), 0.65f);
            } else {
                pal.accent = D2D1::ColorF(p.r * 0.72f, p.g * 0.72f, p.b * 0.72f, 1.0f);
                pal.accentGlow = WithAlpha(p, 0.24f);
            }
        } else if (m.pulseWallStyle == 12) {
            D2D1_COLOR_F p = boostVibrant(m.pulseWallPrim);
            D2D1_COLOR_F s = boostVibrant(m.pulseWallSec);
            if (!pal.isLight) {
                D2D1_COLOR_F baseGlassTop{0.035f, 0.048f, 0.080f, 0.92f};
                D2D1_COLOR_F baseGlassBot{0.025f, 0.036f, 0.062f, 0.94f};
                D2D1_COLOR_F deepTop{p.r * 0.34f, p.g * 0.34f, p.b * 0.34f, 0.92f};
                D2D1_COLOR_F deepBot{s.r * 0.22f, s.g * 0.22f, s.b * 0.22f, 0.94f};
                pal.bgTop = LerpCol(baseGlassTop, deepTop, 0.76f);
                pal.bgBot = LerpCol(baseGlassBot, deepBot, 0.76f);
                pal.bgMid = LerpCol(pal.bgTop, pal.bgBot, 0.50f);
                D2D1_COLOR_F rimA = LerpCol(p, D2D1::ColorF(0.96f, 0.98f, 1.0f, 1.0f), 0.10f);
                D2D1_COLOR_F rimB = LerpCol(s, D2D1::ColorF(0.96f, 0.98f, 1.0f, 1.0f), 0.10f);
                pal.borderTop = WithAlpha(rimA, 0.96f);
                pal.borderBot = WithAlpha(rimB, 0.88f);
                pal.specularTop = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f);
                pal.accent = p;
                pal.accentGlow = WithAlpha(rimA, 0.22f);
                pal.cardBg = LerpCol(pal.cardBg, WithAlpha(rimA, 0.11f), 0.55f);
                pal.cardBorder = LerpCol(pal.cardBorder, WithAlpha(rimA, 0.38f), 0.65f);
            } else {
                pal.accent = D2D1::ColorF(p.r * 0.70f, p.g * 0.70f, p.b * 0.70f, 1.0f);
                pal.accentGlow = WithAlpha(p, 0.24f);
            }
        } else {
            struct PwSpec { D2D1_COLOR_F c0, c1, border, glow; };
            static const PwSpec kPw[11] = {
                {{0.03f,0.04f,0.07f,0.88f}, {0.04f,0.05f,0.09f,0.92f}, {0.85f,0.92f,1.00f,0.45f}, {0.50f,0.80f,1.00f,0.32f}}, // 0 Clear Minimal
                {{0.06f,0.08f,0.13f,0.86f}, {0.09f,0.11f,0.18f,0.90f}, {0.72f,0.86f,1.00f,0.58f}, {0.42f,0.75f,0.98f,0.34f}}, // 1 Floating Glass
                {{0.04f,0.05f,0.08f,0.93f}, {0.06f,0.08f,0.12f,0.95f}, {0.85f,0.90f,1.00f,0.48f}, {0.55f,0.65f,0.85f,0.30f}}, // 2 Obsidian Matte
                {{0.03f,0.06f,0.12f,0.89f}, {0.07f,0.05f,0.16f,0.92f}, {0.10f,0.88f,1.00f,0.88f}, {0.48f,0.38f,1.00f,0.42f}}, // 3 Neon Cyan Pulse
                {{0.04f,0.04f,0.07f,0.88f}, {0.06f,0.05f,0.09f,0.92f}, {1.00f,0.22f,0.55f,0.86f}, {0.15f,0.88f,0.95f,0.40f}}, // 4 RGB Spectrum
                {{0.08f,0.04f,0.08f,0.90f}, {0.12f,0.07f,0.04f,0.93f}, {1.00f,0.74f,0.12f,0.88f}, {0.96f,0.18f,0.55f,0.40f}}, // 5 Cyberpunk HUD
                {{0.02f,0.10f,0.12f,0.88f}, {0.08f,0.04f,0.15f,0.92f}, {0.16f,0.95f,0.65f,0.88f}, {0.55f,0.35f,1.00f,0.42f}}, // 6 Aurora Borealis
                {{0.14f,0.06f,0.12f,0.86f}, {0.09f,0.06f,0.16f,0.90f}, {1.00f,0.48f,0.72f,0.86f}, {0.82f,0.42f,0.98f,0.40f}}, // 7 Sakura Blossom
                {{0.16f,0.05f,0.12f,0.88f}, {0.06f,0.04f,0.16f,0.92f}, {1.00f,0.44f,0.22f,0.86f}, {0.95f,0.18f,0.65f,0.40f}}, // 8 Synthwave Sunset
                {{0.12f,0.18f,0.28f,0.82f}, {0.08f,0.14f,0.22f,0.86f}, {0.78f,0.94f,1.00f,0.82f}, {0.42f,0.78f,0.98f,0.36f}}, // 9 Arctic Frost
                {{0.02f,0.07f,0.05f,0.90f}, {0.03f,0.09f,0.06f,0.93f}, {0.14f,0.96f,0.48f,0.88f}, {0.08f,0.72f,0.52f,0.38f}}  // 10 Emerald Matrix
            };
            const auto& pw = kPw[m.pulseWallStyle];
            if (!pal.isLight) {
                pal.bgTop = LerpCol(pal.bgTop, pw.c0, 0.85f);
                pal.bgMid = LerpCol(pal.bgMid, LerpCol(pw.c0, pw.c1, 0.5f), 0.85f);
                pal.bgBot = LerpCol(pal.bgBot, pw.c1, 0.85f);
                pal.borderTop = pw.border;
                pal.borderBot = WithAlpha(pw.glow, 0.55f);
                pal.accent = D2D1::ColorF(pw.border.r, pw.border.g, pw.border.b, 1.0f);
                pal.accentGlow = WithAlpha(pw.glow, 0.48f);
                pal.cardBg = LerpCol(pal.cardBg, WithAlpha(pw.border, 0.10f), 0.55f);
                pal.cardBorder = LerpCol(pal.cardBorder, WithAlpha(pw.border, 0.32f), 0.65f);
            } else {
                pal.accent = D2D1::ColorF(pw.border.r * 0.72f, pw.border.g * 0.72f, pw.border.b * 0.72f, 1.0f);
                pal.accentGlow = WithAlpha(pw.border, 0.30f);
                pal.borderTop = LerpCol(pal.borderTop, pw.border, 0.45f);
            }
        }
        // Fallback song blend only when FluidicWall isn't already publishing live_theme.dat
        if (!m.liveThemeSynced && m.settings.wallpaperSync && m.songBlend > 0.01f && !pal.isLight) {
            float k = std::clamp(m.songBlend, 0.0f, 1.0f);
            D2D1_COLOR_F ac = boostVibrant(m.adaptiveAccent);
            D2D1_COLOR_F sc = boostVibrant(m.adaptiveSecondary);
            pal.bgTop = LerpCol(pal.bgTop, D2D1::ColorF(ac.r * 0.52f, ac.g * 0.52f, ac.b * 0.56f, pal.bgTop.a), k);
            pal.bgBot = LerpCol(pal.bgBot, D2D1::ColorF(sc.r * 0.32f, sc.g * 0.32f, sc.b * 0.36f, pal.bgBot.a), k);
            pal.bgMid = LerpCol(pal.bgTop, pal.bgBot, 0.50f);
            pal.accent = LerpCol(pal.accent, ac, k);
            pal.accentGlow = WithAlpha(pal.accent, 0.52f);
            pal.borderTop = LerpCol(pal.borderTop, WithAlpha(pal.accent, 0.94f), k);
            pal.borderBot = LerpCol(pal.borderBot, WithAlpha(sc, 0.68f), k);
        }
        return pal;
    }

    // Use the three-layer blended accent colors computed in app.cpp Tick():
    // adaptiveAccent/adaptiveSecondary already include wallpaper → song → screen blending
    if (m.settings.wallpaperSync && m.hasWallpaperAccent) {
        // Three-layer blended colors (wallpaper → song → screen)
        // Top = adaptiveAccent (song primary), Bottom = adaptiveSecondary (song secondary)
        // This creates a real gradient between song cover colors.
        D2D1_COLOR_F ac = m.adaptiveAccent;
        D2D1_COLOR_F sc = m.adaptiveSecondary;
        float lum = 0.299f * ac.r + 0.587f * ac.g + 0.114f * ac.b;
        if (lum < 0.45f) {
            float k = std::clamp((0.58f - lum) * 0.85f, 0.18f, 0.48f);
            ac = LerpCol(ac, D2D1::ColorF(1, 1, 1, 1), k);
        }
        float lum2 = 0.299f * sc.r + 0.587f * sc.g + 0.114f * sc.b;
        if (lum2 < 0.45f) {
            float k = std::clamp((0.58f - lum2) * 0.85f, 0.18f, 0.48f);
            sc = LerpCol(sc, D2D1::ColorF(1, 1, 1, 1), k);
        }
        D2D1_COLOR_F top = ac;
        D2D1_COLOR_F bot = sc;
        float blend = 0.92f;
        pal.bgTop = LerpCol(pal.bgTop, top, blend);
        pal.bgMid = LerpCol(pal.bgMid, LerpCol(top, bot, 0.5f), blend);
        pal.bgBot = LerpCol(pal.bgBot, bot, blend);
        pal.accent = ac;
        pal.accentGlow = WithAlpha(ac, 0.55f);
        pal.borderTop = LerpCol(pal.borderTop, WithAlpha(ac, 0.92f), 0.85f);
        pal.cardBg = LerpCol(pal.cardBg, WithAlpha(ac, 0.12f), 0.48f);
        pal.cardBorder = LerpCol(pal.cardBorder, WithAlpha(ac, 0.45f), 0.72f);
    }

    if (m.settings.useCustomAccent) {
        uint32_t c = m.settings.customAccentColor;
        D2D1_COLOR_F ca{
            ((c >> 16) & 0xFF) / 255.0f,
            ((c >> 8) & 0xFF) / 255.0f,
            (c & 0xFF) / 255.0f,
            1.0f
        };
        pal.accent = ca;
        pal.accentGlow = WithAlpha(ca, 0.56f);
        pal.borderTop = WithAlpha(ca, 0.94f);
        pal.cardBorder = LerpCol(pal.cardBorder, WithAlpha(ca, 0.42f), 0.55f);
    }
    if (!m.settings.enableAcrylic) {
        pal.bgTop.a = 0.99f;
        pal.bgMid.a = 0.99f;
        pal.bgBot.a = 0.99f;
        pal.isGlass = false;
    }
    return pal;
}

void IslandRenderer::StepSmoothTheme(const RenderModel& m) {
    ThemePalette target = ResolvePalette(m);
    D2D1_COLOR_F targetAcc = EffectiveAccent(target, m);

    if (!hasSmoothPal_ || !m.settings.smoothColorTransitions) {
        smoothPal_ = target;
        smoothAccent_ = targetAcc;
        hasSmoothPal_ = true;
    } else {
        float k = 1.0f - std::exp(-std::clamp(m.dtSec, 0.001f, 0.05f) * 4.0f);
        smoothPal_.name = target.name;
        smoothPal_.isLight = target.isLight;
        smoothPal_.isGlass = target.isGlass;
        smoothPal_.bgTop = LerpCol(smoothPal_.bgTop, target.bgTop, k);
        smoothPal_.bgMid = LerpCol(smoothPal_.bgMid, target.bgMid, k);
        smoothPal_.bgBot = LerpCol(smoothPal_.bgBot, target.bgBot, k);
        smoothPal_.accent = LerpCol(smoothPal_.accent, target.accent, k);
        smoothPal_.accentGlow = LerpCol(smoothPal_.accentGlow, target.accentGlow, k);
        smoothPal_.borderTop = LerpCol(smoothPal_.borderTop, target.borderTop, k);
        smoothPal_.borderBot = LerpCol(smoothPal_.borderBot, target.borderBot, k);
        smoothPal_.specularTop = LerpCol(smoothPal_.specularTop, target.specularTop, k);
        smoothPal_.cardBg = LerpCol(smoothPal_.cardBg, target.cardBg, k);
        smoothPal_.cardBgHover = LerpCol(smoothPal_.cardBgHover, target.cardBgHover, k);
        smoothPal_.cardBorder = LerpCol(smoothPal_.cardBorder, target.cardBorder, k);
        smoothPal_.textPrimary = LerpCol(smoothPal_.textPrimary, target.textPrimary, k);
        smoothPal_.textSecondary = LerpCol(smoothPal_.textSecondary, target.textSecondary, k);
        smoothPal_.textMuted = LerpCol(smoothPal_.textMuted, target.textMuted, k);
        smoothPal_.trackBg = LerpCol(smoothPal_.trackBg, target.trackBg, k);
        smoothPal_.tabTrackBg = LerpCol(smoothPal_.tabTrackBg, target.tabTrackBg, k);
        smoothPal_.tabActiveBg = LerpCol(smoothPal_.tabActiveBg, target.tabActiveBg, k);
        smoothPal_.pillBtnBg = LerpCol(smoothPal_.pillBtnBg, target.pillBtnBg, k);
        smoothPal_.pillBtnHover = LerpCol(smoothPal_.pillBtnHover, target.pillBtnHover, k);
        smoothPal_.statusOk = LerpCol(smoothPal_.statusOk, target.statusOk, k);
        smoothPal_.statusAi = LerpCol(smoothPal_.statusAi, target.statusAi, k);
        smoothAccent_ = LerpCol(smoothAccent_, targetAcc, k);
    }

    // Real-time WASAPI spectrum equalizer bars with fast kick attack & musical release
    float dtC = std::clamp(m.dtSec, 0.001f, 0.05f);
    float atkK = 1.0f - std::exp(-dtC * 46.0f);
    float relK = 1.0f - std::exp(-dtC * 15.0f);
    for (int b = 0; b < 6; b++) {
        float targetBar = (m.settings.pulseToMusic && m.media.isPlaying) ? std::clamp(m.media.spectrum[b], 0.0f, 1.0f) : 0.0f;
        float eqK = (targetBar > eqBars_[b]) ? atkK : relK;
        eqBars_[b] += (targetBar - eqBars_[b]) * eqK;
    }
}

D2D1_COLOR_F IslandRenderer::EffectiveAccent(const ThemePalette& pal, const RenderModel& m) const {
    if (m.userThemeEnabled && m.hasUserAccent) {
        return m.userAccentColor;
    }
    if (m.settings.useCustomAccent) {
        return pal.accent;
    }
    if (m.hasFluidicWallTheme && m.pulseWallStyle >= 0 && m.pulseWallStyle <= 12) {
        return pal.accent;
    }
    if (hasArtAccent_ && m.media.hasSession && m.media.isMusic && m.media.isPlaying) {
        if (pal.isLight) {
            return D2D1::ColorF(artAccent_.r * 0.64f, artAccent_.g * 0.64f, artAccent_.b * 0.64f, 1.0f);
        }
        // Boost luminance so accent buttons/text contrast sharply against cover-tinted dark glass
        float lum = 0.299f * artAccent_.r + 0.587f * artAccent_.g + 0.114f * artAccent_.b;
        if (lum < 0.56f) {
            float lift = std::clamp((0.58f - lum) * 0.85f, 0.18f, 0.48f);
            return LerpCol(artAccent_, D2D1::ColorF(1, 1, 1, 1), lift);
        }
        return artAccent_;
    }
    if (m.hasFluidicWallTheme && m.pulseWallStyle >= 0 && m.pulseWallStyle <= 12) {
        return pal.accent;
    }
    if (m.settings.wallpaperSync && m.hasWallpaperAccent) {
        return pal.isLight ? D2D1::ColorF(m.wallpaperAccent.r * 0.72f, m.wallpaperAccent.g * 0.72f, m.wallpaperAccent.b * 0.72f, 1.0f)
                           : m.wallpaperAccent;
    }
    return pal.accent;
}

void IslandRenderer::AddHit(const D2D1_RECT_F& r, HitAction act, int payload) {
    hits_.push_back({r, act, payload});
}

bool IslandRenderer::IsHovered(const D2D1_RECT_F& r, D2D1_POINT_2F pt) const {
    return pt.x >= r.left && pt.x <= r.right && pt.y >= r.top && pt.y <= r.bottom;
}

HitZone IslandRenderer::HitTest(float xDip, float yDip) const {
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (xDip >= it->rect.left && xDip <= it->rect.right &&
            yDip >= it->rect.top && yDip <= it->rect.bottom) {
            return *it;
        }
    }
    return {};
}

bool IslandRenderer::BuildNotchGeometry(const D2D1_RECT_F& box, float earR, float botR, bool closed, ComPtr<ID2D1PathGeometry>& out) const {
    if (FAILED(d2dFactory_->CreatePathGeometry(out.Put()))) return false;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out->Open(sink.Put()))) return false;

    float l = box.left, r = box.right, t = box.top, b = box.bottom;
    earR = std::max(0.5f, std::min(earR, (b - t) * 0.45f));
    botR = std::max(0.5f, std::min(botR, std::min((r - l) * 0.45f, (b - t) - earR - 0.5f)));

    sink->BeginFigure(D2D1::Point2F(l - earR, t), closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(l, t + earR), D2D1::SizeF(earR, earR), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(l, b - botR));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(l + botR, b), D2D1::SizeF(botR, botR), 0.0f,
                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r - botR, b));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r, b - botR), D2D1::SizeF(botR, botR), 0.0f,
                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r, t + earR));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r + earR, t), D2D1::SizeF(earR, earR), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close());
}

void IslandRenderer::FillLinearGradientGeometry(ID2D1Geometry* geo, const D2D1_RECT_F& bounds, D2D1_COLOR_F c0, D2D1_COLOR_F c1, D2D1_COLOR_F c2) {
    D2D1_GRADIENT_STOP stops[3] = {{0.0f, c0}, {0.48f, c1}, {1.0f, c2}};
    ComPtr<ID2D1GradientStopCollection> coll;
    if (FAILED(dc_->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.Put()))) return;
    ComPtr<ID2D1LinearGradientBrush> lgb;
    if (SUCCEEDED(dc_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(bounds.left, bounds.top),
                                                D2D1::Point2F(bounds.left, bounds.bottom)),
            coll.Get(), lgb.Put()))) {
        dc_->FillGeometry(geo, lgb.Get());
    }
}

void IslandRenderer::DrawRoundedBitmap(ID2D1Bitmap* bmp, const D2D1_RECT_F& r, float rad) {
    if (!bmp) return;
    D2D1_SIZE_F bmpSz = bmp->GetSize();
    if (bmpSz.width <= 0.0f || bmpSz.height <= 0.0f) return;
    float rw = r.right - r.left;
    float rh = r.bottom - r.top;
    float scale = std::max(rw / bmpSz.width, rh / bmpSz.height);
    float dw = bmpSz.width * scale;
    float dh = bmpSz.height * scale;
    float ox = r.left + (rw - dw) * 0.5f;
    float oy = r.top + (rh - dh) * 0.5f;

    ComPtr<ID2D1BitmapBrush> bmpBrush;
    D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    if (SUCCEEDED(dc_->CreateBitmapBrush(bmp, bbp, bmpBrush.Put()))) {
        bmpBrush->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(ox, oy));
        dc_->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), bmpBrush.Get());
    }
}

void IslandRenderer::DrawQrCode(const D2D1_RECT_F& r, const std::vector<uint8_t>& mods, int qrSize) {
    FillRoundRect(r, 10.0f, D2D1::ColorF(1, 1, 1, 0.98f));
    if (qrSize <= 0 || mods.size() < static_cast<size_t>(qrSize * qrSize)) return;
    float pad = 8.0f;
    float side = std::min(r.right - r.left, r.bottom - r.top) - pad * 2.0f;
    float cell = side / static_cast<float>(qrSize);
    float x0 = r.left + ((r.right - r.left) - side) * 0.5f;
    float y0 = r.top + ((r.bottom - r.top) - side) * 0.5f;
    brush_->SetColor(D2D1::ColorF(0.05f, 0.07f, 0.11f, 1.0f));
    for (int row = 0; row < qrSize; row++) {
        for (int col = 0; col < qrSize; col++) {
            if (mods[row * qrSize + col]) {
                D2D1_RECT_F mr{x0 + col * cell, y0 + row * cell, x0 + (col + 1) * cell + 0.35f, y0 + (row + 1) * cell + 0.35f};
                dc_->FillRectangle(mr, brush_.Get());
            }
        }
    }
}

void IslandRenderer::FillRoundRect(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F col) {
    brush_->SetColor(col);
    dc_->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), brush_.Get());
}

void IslandRenderer::StrokeRoundRect(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F col, float w) {
    brush_->SetColor(col);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), brush_.Get(), w);
}

void IslandRenderer::DrawGlassCard(const D2D1_RECT_F& r, float rad, const ThemePalette& pal, bool hovered) {
    FillRoundRect(r, rad, hovered ? pal.cardBgHover : pal.cardBg);
    StrokeRoundRect(r, rad, pal.cardBorder, 1.0f);
    if (pal.isGlass && (r.right - r.left) > 24.0f) {
        brush_->SetColor(WithAlpha(pal.specularTop, pal.isLight ? 0.55f : 0.14f));
        dc_->DrawLine(D2D1::Point2F(r.left + rad, r.top + 1.0f),
                      D2D1::Point2F(r.right - rad, r.top + 1.0f), brush_.Get(), 1.0f);
    }
}

void IslandRenderer::DrawTextStr(const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    if (!fmt || txt.empty()) return;
    brush_->SetColor(col);
    dc_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, r, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void IslandRenderer::DrawSparkline(const D2D1_RECT_F& r, const std::vector<float>& vals, D2D1_COLOR_F col, const ThemePalette& pal) {
    FillRoundRect(r, 9.0f, WithAlpha(pal.trackBg, pal.isLight ? 0.08f : 0.35f));
    if (vals.size() < 2) return;
    float w = r.right - r.left - 10.0f;
    float h = r.bottom - r.top - 12.0f;
    float x0 = r.left + 5.0f;
    float y0 = r.bottom - 5.0f;

    ComPtr<ID2D1PathGeometry> linePath, areaPath;
    if (FAILED(d2dFactory_->CreatePathGeometry(linePath.Put())) ||
        FAILED(d2dFactory_->CreatePathGeometry(areaPath.Put()))) return;
    ComPtr<ID2D1GeometrySink> lineSink, areaSink;
    if (FAILED(linePath->Open(lineSink.Put())) || FAILED(areaPath->Open(areaSink.Put()))) return;

    for (size_t i = 0; i < vals.size(); i++) {
        float px = x0 + w * static_cast<float>(i) / static_cast<float>(vals.size() - 1);
        float py = y0 - h * std::clamp(vals[i] / 100.0f, 0.0f, 1.0f);
        if (i == 0) {
            lineSink->BeginFigure(D2D1::Point2F(px, py), D2D1_FIGURE_BEGIN_HOLLOW);
            areaSink->BeginFigure(D2D1::Point2F(px, y0), D2D1_FIGURE_BEGIN_FILLED);
            areaSink->AddLine(D2D1::Point2F(px, py));
        } else {
            lineSink->AddLine(D2D1::Point2F(px, py));
            areaSink->AddLine(D2D1::Point2F(px, py));
        }
    }
    areaSink->AddLine(D2D1::Point2F(x0 + w, y0));
    lineSink->EndFigure(D2D1_FIGURE_END_OPEN);
    areaSink->EndFigure(D2D1_FIGURE_END_CLOSED);
    lineSink->Close();
    areaSink->Close();

    FillLinearGradientGeometry(areaPath.Get(), r, WithAlpha(col, 0.28f), WithAlpha(col, 0.10f), WithAlpha(col, 0.01f));
    brush_->SetColor(col);
    dc_->DrawGeometry(linePath.Get(), brush_.Get(), 1.9f);
}

void IslandRenderer::DrawRing(D2D1_POINT_2F c, float r, float thick, float pct01, D2D1_COLOR_F fg, D2D1_COLOR_F bg) {
    brush_->SetColor(bg);
    dc_->DrawEllipse(D2D1::Ellipse(c, r, r), brush_.Get(), thick);
    pct01 = std::clamp(pct01, 0.0f, 1.0f);
    if (pct01 <= 0.005f) return;
    if (pct01 >= 0.999f) {
        brush_->SetColor(fg);
        dc_->DrawEllipse(D2D1::Ellipse(c, r, r), brush_.Get(), thick);
        return;
    }

    float startAng = -static_cast<float>(M_PI) / 2.0f;
    float endAng = startAng + pct01 * 2.0f * static_cast<float>(M_PI);
    D2D1_POINT_2F p0{c.x + r * std::cos(startAng), c.y + r * std::sin(startAng)};
    D2D1_POINT_2F p1{c.x + r * std::cos(endAng), c.y + r * std::sin(endAng)};

    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put()))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(sink.Put()))) return;
    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
    D2D1_ARC_SEGMENT arc{p1, D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                         (pct01 > 0.5f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL};
    sink->AddArc(&arc);
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    brush_->SetColor(fg);
    dc_->DrawGeometry(path.Get(), brush_.Get(), thick);
}

void IslandRenderer::DrawIconPlay(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f + 1.0f;
    float cy = (r.top + r.bottom) * 0.5f;
    float s = std::min(r.right - r.left, r.bottom - r.top) * 0.34f;
    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put()))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(sink.Put()))) return;
    sink->BeginFigure(D2D1::Point2F(cx - s * 0.75f, cy - s), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + s, cy));
    sink->AddLine(D2D1::Point2F(cx - s * 0.75f, cy + s));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    brush_->SetColor(col);
    dc_->FillGeometry(path.Get(), brush_.Get());
}

void IslandRenderer::DrawIconPause(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    float h = std::min(r.right - r.left, r.bottom - r.top) * 0.34f;
    FillRoundRect({cx - 5.8f, cy - h, cx - 2.6f, cy + h}, 1.4f, col);
    FillRoundRect({cx + 2.6f, cy - h, cx + 5.8f, cy + h}, 1.4f, col);
}

void IslandRenderer::DrawIconPrev(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    float s = std::min(r.right - r.left, r.bottom - r.top) * 0.28f;
    FillRoundRect({cx - s * 1.15f, cy - s, cx - s * 0.78f, cy + s}, 1.0f, col);
    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put()))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(sink.Put()))) return;
    sink->BeginFigure(D2D1::Point2F(cx + s * 1.05f, cy - s), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx - s * 0.55f, cy));
    sink->AddLine(D2D1::Point2F(cx + s * 1.05f, cy + s));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    brush_->SetColor(col);
    dc_->FillGeometry(path.Get(), brush_.Get());
}

void IslandRenderer::DrawIconNext(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    float s = std::min(r.right - r.left, r.bottom - r.top) * 0.28f;
    FillRoundRect({cx + s * 0.78f, cy - s, cx + s * 1.15f, cy + s}, 1.0f, col);
    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(d2dFactory_->CreatePathGeometry(path.Put()))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(sink.Put()))) return;
    sink->BeginFigure(D2D1::Point2F(cx - s * 1.05f, cy - s), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + s * 0.55f, cy));
    sink->AddLine(D2D1::Point2F(cx - s * 1.05f, cy + s));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    brush_->SetColor(col);
    dc_->FillGeometry(path.Get(), brush_.Get());
}

void IslandRenderer::DrawIconSpeaker(const D2D1_RECT_F& r, bool muted, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f - 1.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    ComPtr<ID2D1PathGeometry> cone;
    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(cone.Put()))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(cone->Open(sink.Put()))) {
            sink->BeginFigure(D2D1::Point2F(cx - 5.5f, cy - 2.4f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx - 2.5f, cy - 2.4f));
            sink->AddLine(D2D1::Point2F(cx + 1.5f, cy - 5.5f));
            sink->AddLine(D2D1::Point2F(cx + 1.5f, cy + 5.5f));
            sink->AddLine(D2D1::Point2F(cx - 2.5f, cy + 2.4f));
            sink->AddLine(D2D1::Point2F(cx - 5.5f, cy + 2.4f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            brush_->SetColor(col);
            dc_->FillGeometry(cone.Get(), brush_.Get());
        }
    }
    brush_->SetColor(col);
    if (muted) {
        dc_->DrawLine(D2D1::Point2F(cx + 3.5f, cy - 3.0f), D2D1::Point2F(cx + 8.0f, cy + 3.0f), brush_.Get(), 1.5f);
        dc_->DrawLine(D2D1::Point2F(cx + 8.0f, cy - 3.0f), D2D1::Point2F(cx + 3.5f, cy + 3.0f), brush_.Get(), 1.5f);
    } else {
        dc_->DrawLine(D2D1::Point2F(cx + 4.0f, cy - 2.6f), D2D1::Point2F(cx + 4.0f, cy + 2.6f), brush_.Get(), 1.4f);
        dc_->DrawLine(D2D1::Point2F(cx + 6.6f, cy - 4.5f), D2D1::Point2F(cx + 6.6f, cy + 4.5f), brush_.Get(), 1.4f);
    }
}

void IslandRenderer::DrawIconSun(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    brush_->SetColor(col);
    dc_->FillEllipse(D2D1::Ellipse({cx, cy}, 3.2f, 3.2f), brush_.Get());
    for (int i = 0; i < 8; i++) {
        float a = i * static_cast<float>(M_PI) * 0.25f;
        dc_->DrawLine(D2D1::Point2F(cx + 4.8f * std::cos(a), cy + 4.8f * std::sin(a)),
                      D2D1::Point2F(cx + 6.8f * std::cos(a), cy + 6.8f * std::sin(a)), brush_.Get(), 1.3f);
    }
}

void IslandRenderer::DrawIconMic(const D2D1_RECT_F& r, bool muted, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    FillRoundRect({cx - 2.3f, cy - 6.0f, cx + 2.3f, cy + 1.0f}, 2.2f, col);
    brush_->SetColor(col);
    dc_->DrawLine(D2D1::Point2F(cx - 4.2f, cy - 1.0f), D2D1::Point2F(cx - 4.2f, cy + 1.5f), brush_.Get(), 1.3f);
    dc_->DrawLine(D2D1::Point2F(cx + 4.2f, cy - 1.0f), D2D1::Point2F(cx + 4.2f, cy + 1.5f), brush_.Get(), 1.3f);
    dc_->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 1.5f), D2D1::Point2F(cx + 4.2f, cy + 1.5f), brush_.Get(), 1.3f);
    dc_->DrawLine(D2D1::Point2F(cx, cy + 1.5f), D2D1::Point2F(cx, cy + 5.2f), brush_.Get(), 1.3f);
    dc_->DrawLine(D2D1::Point2F(cx - 2.8f, cy + 5.2f), D2D1::Point2F(cx + 2.8f, cy + 5.2f), brush_.Get(), 1.3f);
    if (muted) {
        dc_->DrawLine(D2D1::Point2F(cx - 5.5f, cy - 5.5f), D2D1::Point2F(cx + 5.5f, cy + 5.5f), brush_.Get(), 1.6f);
    }
}

void IslandRenderer::DrawIconCollapse(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    brush_->SetColor(col);
    dc_->DrawLine(D2D1::Point2F(cx - 4.5f, cy + 2.0f), D2D1::Point2F(cx, cy - 2.5f), brush_.Get(), 1.7f);
    dc_->DrawLine(D2D1::Point2F(cx, cy - 2.5f), D2D1::Point2F(cx + 4.5f, cy + 2.0f), brush_.Get(), 1.7f);
}

void IslandRenderer::DrawIconShuffle(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    brush_->SetColor(col);
    dc_->DrawLine(D2D1::Point2F(cx - 6.0f, cy + 6.0f), D2D1::Point2F(cx - 4.0f, cy), brush_.Get(), 1.6f);
    dc_->DrawLine(D2D1::Point2F(cx + 6.0f, cy - 6.0f), D2D1::Point2F(cx + 4.0f, cy), brush_.Get(), 1.6f);
    dc_->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 6.0f), D2D1::Point2F(cx - 2.0f, cy), brush_.Get(), 1.6f);
    dc_->DrawLine(D2D1::Point2F(cx + 4.0f, cy + 6.0f), D2D1::Point2F(cx + 2.0f, cy), brush_.Get(), 1.6f);
}

void IslandRenderer::DrawIconRepeat(const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    float r2 = std::min(r.right - r.left, r.bottom - r.top) * 0.28f;
    brush_->SetColor(col);
    dc_->DrawEllipse(D2D1::Ellipse({cx, cy}, r2, r2), brush_.Get(), 1.5f);
    dc_->DrawLine(D2D1::Point2F(cx + r2 * 0.6f, cy - r2 * 0.6f), D2D1::Point2F(cx + r2 * 0.8f, cy - r2 * 0.2f), brush_.Get(), 1.6f);
    dc_->DrawLine(D2D1::Point2F(cx - r2 * 0.6f, cy + r2 * 0.6f), D2D1::Point2F(cx - r2 * 0.8f, cy + r2 * 0.2f), brush_.Get(), 1.6f);
}

void IslandRenderer::DrawIconBattery(const D2D1_RECT_F& r, int pct, bool charging, D2D1_COLOR_F col, D2D1_COLOR_F track) {
    float cy = (r.top + r.bottom) * 0.5f;
    D2D1_RECT_F body{r.left, cy - 5.0f, r.right - 2.5f, cy + 5.0f};
    FillRoundRect(body, 2.5f, track);
    StrokeRoundRect(body, 2.5f, WithAlpha(col, 0.72f), 1.0f);
    FillRoundRect({body.right + 0.5f, cy - 2.2f, body.right + 2.3f, cy + 2.2f}, 0.8f, WithAlpha(col, 0.65f));
    float fillMax = (body.right - body.left) - 4.0f;
    float fillW = fillMax * std::clamp(pct / 100.0f, 0.08f, 1.0f);
    D2D1_COLOR_F fillCol = charging ? D2D1::ColorF(0.28f, 0.90f, 0.55f, 1.0f)
                         : (pct <= 20 ? D2D1::ColorF(0.98f, 0.35f, 0.35f, 1.0f) : col);
    FillRoundRect({body.left + 2.0f, body.top + 2.0f, body.left + 2.0f + fillW, body.bottom - 2.0f}, 1.2f, fillCol);
}

void IslandRenderer::DrawTabGlyph(int tabIdx, const D2D1_RECT_F& r, D2D1_COLOR_F col) {
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    brush_->SetColor(col);
    switch (tabIdx) {
        case 0:
            dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.0f, 4.0f), brush_.Get(), 1.3f);
            dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.4f, 1.4f), brush_.Get());
            break;
        case 1:
            FillRoundRect({cx - 4.0f, cy - 1.5f, cx - 2.2f, cy + 4.0f}, 0.8f, col);
            FillRoundRect({cx - 0.9f, cy - 4.5f, cx + 0.9f, cy + 4.0f}, 0.8f, col);
            FillRoundRect({cx + 2.2f, cy - 2.5f, cx + 4.0f, cy + 4.0f}, 0.8f, col);
            break;
        case 2:
            dc_->DrawLine(D2D1::Point2F(cx - 5.0f, cy + 1.0f), D2D1::Point2F(cx - 2.0f, cy + 1.0f), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx - 2.0f, cy + 1.0f), D2D1::Point2F(cx - 0.3f, cy - 3.5f), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx - 0.3f, cy - 3.5f), D2D1::Point2F(cx + 1.8f, cy + 3.2f), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx + 1.8f, cy + 3.2f), D2D1::Point2F(cx + 3.3f, cy), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx + 3.3f, cy), D2D1::Point2F(cx + 5.0f, cy), brush_.Get(), 1.3f);
            break;
        case 3:
            StrokeRoundRect({cx - 4.5f, cy - 3.5f, cx + 4.5f, cy + 4.0f}, 1.8f, col, 1.2f);
            dc_->DrawLine(D2D1::Point2F(cx - 4.0f, cy + 0.5f), D2D1::Point2F(cx + 4.0f, cy + 0.5f), brush_.Get(), 1.1f);
            break;
        case 4:
            StrokeRoundRect({cx - 3.5f, cy - 4.0f, cx + 3.5f, cy + 4.2f}, 1.5f, col, 1.2f);
            FillRoundRect({cx - 1.8f, cy - 5.0f, cx + 1.8f, cy - 3.2f}, 0.8f, col);
            break;
        case 5:
            dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.2f, 4.2f), brush_.Get(), 1.25f);
            dc_->DrawLine(D2D1::Point2F(cx, cy), D2D1::Point2F(cx, cy - 2.5f), brush_.Get(), 1.2f);
            dc_->DrawLine(D2D1::Point2F(cx, cy), D2D1::Point2F(cx + 2.2f, cy + 0.8f), brush_.Get(), 1.2f);
            break;
        case 6:
            dc_->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.6f), D2D1::Point2F(cx + 4.0f, cy - 2.6f), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx + 4.0f, cy), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx - 4.0f, cy + 2.6f), D2D1::Point2F(cx + 2.0f, cy + 2.6f), brush_.Get(), 1.3f);
            break;
        case 7:
            dc_->DrawLine(D2D1::Point2F(cx, cy - 4.5f), D2D1::Point2F(cx, cy + 4.5f), brush_.Get(), 1.3f);
            dc_->DrawLine(D2D1::Point2F(cx - 4.5f, cy), D2D1::Point2F(cx + 4.5f, cy), brush_.Get(), 1.3f);
            dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.8f, 1.8f), brush_.Get());
            break;
        default: break;
    }
}

void IslandRenderer::Render(const RenderModel& m) {
    if (!dc_ || !memDc_) return;
    hits_.clear();
    UpdateAlbumArt(m.media);
    UpdateMirrorBitmap(m);
    StepSmoothTheme(m);

    // Update tooltip and press feedback animations
    float dt = m.dtSec;
    UpdateTooltip(dt);
    UpdatePressFeedback(dt);

    RECT bindRc{0, 0, physW_, physH_};
    dc_->BindDC(memDc_, &bindRc);
    dc_->BeginDraw();
    dc_->Clear(D2D1::ColorF(0, 0, 0, 0));

    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    float e = std::clamp(m.expandProgress, 0.0f, 1.2f);
    float ec = std::clamp(e, 0.0f, 1.0f);
    float tk = std::clamp(m.tuckProgress, 0.0f, 1.0f) * (1.0f - ec);
    float shFade = std::clamp(1.0f - tk * 1.4f, 0.0f, 1.0f);
    float hideOffset = m.hideProgress * -52.0f;

    float baseW = std::max(46.0f, m.collapsedW);
    if (m.settings.compactPill) {
        baseW = 180.0f;  // Compact micro-pill collapsed width
    }
    float baseH = std::max(5.5f, m.collapsedH);
    float w = baseW + (600.0f - baseW) * e - 3.5f * m.pressAmount;
    float h = baseH + (280.0f - baseH) * e - 1.5f * m.pressAmount;
    bool bottomAnchor = (m.settings.posMode >= 4);
    bool useNotch = (m.settings.dockedNotch || m.isStripMode) && !bottomAnchor;
    float top = bottomAnchor
        ? (static_cast<float>(STAGE_H) - h - 8.0f * (1.0f - tk) + m.hideProgress * 52.0f)
        : ((useNotch ? 0.0f : (8.0f * (1.0f - tk))) + hideOffset);
    float left = (STAGE_W - w) * 0.5f + m.edgeOffsetDip * (1.0f - ec);

    D2D1_RECT_F box{left, top, left + w, top + h};
    currentBounds_ = box;

    if (m.hideProgress < 0.98f) {
        float hb = std::clamp(m.hoverBoost, 0.0f, 1.0f);
        D2D1_COLOR_F neonCore = LerpCol(accent, D2D1::ColorF(1, 1, 1, 1), 0.28f);
        D2D1_COLOR_F borderTopCol = LerpCol(pal.borderTop, WithAlpha(neonCore, 0.95f), hb * 0.82f);
        ComPtr<ID2D1PathGeometry> bodyGeo, rimGeo;
        ComPtr<ID2D1RoundedRectangleGeometry> pillGeo;
        ID2D1Geometry* activeClipGeo = nullptr;
        D2D1_RECT_F activeClipBounds = box;

        if (useNotch) {
            float earR = (m.isStripMode ? 7.0f : (11.0f + (18.0f - 11.0f) * ec)) * (1.0f - tk) + 2.6f * tk;
            float botR = (m.isStripMode ? 10.0f : (16.0f + (26.0f - 16.0f) * ec)) * (1.0f - tk) + 2.8f * tk;

            if (shFade > 0.02f) {
                ComPtr<ID2D1PathGeometry> sh1, sh2;
                if (BuildNotchGeometry({box.left - 2.0f, box.top, box.right + 2.0f, box.bottom + 5.0f * shFade}, earR + 1.0f, botR + 2.0f, true, sh1)) {
                    brush_->SetColor(D2D1::ColorF(0, 0, 0, (pal.isLight ? 0.14f : 0.22f) * shFade));
                    dc_->FillGeometry(sh1.Get(), brush_.Get());
                }
                if (BuildNotchGeometry({box.left - 0.5f, box.top, box.right + 0.5f, box.bottom + 2.0f * shFade}, earR, botR + 0.5f, true, sh2)) {
                    brush_->SetColor(D2D1::ColorF(0, 0, 0, (pal.isLight ? 0.18f : 0.30f) * shFade));
                    dc_->FillGeometry(sh2.Get(), brush_.Get());
                }
            }

            BuildNotchGeometry(box, earR, botR, false, rimGeo);
            // Continuous luminous neon rim halo at rest, boosted further by hover or music beats
            float beatGlow = (m.settings.pulseToMusic && m.media.hasSession && m.media.isPlaying) ? std::clamp(m.media.beatEnergy, 0.0f, 1.0f) : 0.0f;
            float auraK = 0.22f + beatGlow * 0.60f + hb * 0.45f;
            if (rimGeo) {
                brush_->SetColor(WithAlpha(accent, (pal.isLight ? 0.10f : 0.16f) * auraK));
                dc_->DrawGeometry(rimGeo.Get(), brush_.Get(), 7.0f + hb * 2.0f);
                brush_->SetColor(WithAlpha(accent, (pal.isLight ? 0.18f : 0.30f) * auraK));
                dc_->DrawGeometry(rimGeo.Get(), brush_.Get(), 3.6f + hb * 1.0f);
            }

            if (BuildNotchGeometry(box, earR, botR, true, bodyGeo)) {
                D2D1_RECT_F clipBounds{box.left - earR - 2.0f, box.top, box.right + earR + 2.0f, box.bottom + 2.0f};
                activeClipGeo = bodyGeo.Get();
                activeClipBounds = clipBounds;
                if (clipLayer_) {
                    dc_->PushLayer(D2D1::LayerParameters(clipBounds, bodyGeo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), clipLayer_.Get());
                    FillLinearGradientGeometry(bodyGeo.Get(), box, pal.bgTop, pal.bgMid, pal.bgBot);

                    if (m.settings.themeIndex == 2 && !m.hasFluidicWallTheme) {
                        D2D1_GRADIENT_STOP cStops[2] = {{0.0f, D2D1::ColorF(0.98f, 0.42f, 0.72f, 0.16f)}, {1.0f, D2D1::ColorF(0.32f, 0.80f, 1.00f, 0.0f)}};
                        ComPtr<ID2D1GradientStopCollection> cc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(cStops, 2, cc.Put()))) {
                            ComPtr<ID2D1RadialGradientBrush> rgb;
                            if (SUCCEEDED(dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({box.right - w * 0.22f, box.top + h * 0.25f}, {0, 0}, w * 0.65f, h * 0.85f), cc.Get(), rgb.Put()))) {
                                dc_->FillRectangle(clipBounds, rgb.Get());
                            }
                        }
                    }

                    bool useLocalArt = !m.liveThemeSynced && m.media.hasSession && m.media.isMusic && hasArtAccent_ && m.media.isPlaying;
                    float baseGlowAlpha = m.hasFluidicWallTheme ? std::min(pal.accentGlow.a, pal.isLight ? 0.16f : 0.22f)
                                                                : std::max(pal.accentGlow.a, pal.isLight ? 0.18f : 0.30f);
                    float beatBoost = beatGlow * (pal.isLight ? 0.08f : 0.12f);
                    D2D1_COLOR_F glowBase = useLocalArt ? artAccent_ : accent;
                    D2D1_COLOR_F glowCol = WithAlpha(glowBase, std::min(0.42f, baseGlowAlpha + beatBoost));
                    D2D1_GRADIENT_STOP gStops[2] = {{0.0f, glowCol}, {1.0f, WithAlpha(glowCol, 0.0f)}};
                    ComPtr<ID2D1GradientStopCollection> gc;
                    if (SUCCEEDED(dc_->CreateGradientStopCollection(gStops, 2, gc.Put()))) {
                        ComPtr<ID2D1RadialGradientBrush> rgb;
                        if (SUCCEEDED(dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({box.left + w * 0.22f, box.top + h * 0.42f}, {0, 0}, w * 0.55f, std::max(55.0f, h * 0.75f)), gc.Get(), rgb.Put()))) {
                            dc_->FillRectangle(clipBounds, rgb.Get());
                        }
                    }

                    // Cursor-tracking neon hover spotlight inside the glass
                    if (hb > 0.02f) {
                        float spotR = (ec > 0.25f) ? 140.0f : 86.0f;
                        D2D1_GRADIENT_STOP nStops[2] = {{0.0f, WithAlpha(neonCore, (pal.isLight ? 0.18f : 0.24f) * hb)}, {1.0f, WithAlpha(neonCore, 0.0f)}};
                        ComPtr<ID2D1GradientStopCollection> nc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(nStops, 2, nc.Put()))) {
                            ComPtr<ID2D1RadialGradientBrush> nrgb;
                            if (SUCCEEDED(dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(m.mousePos, {0, 0}, spotR, spotR * 0.72f), nc.Get(), nrgb.Put()))) {
                                dc_->FillRectangle(clipBounds, nrgb.Get());
                            }
                        }
                    }

                    if (pal.isGlass) {
                        D2D1_RECT_F sheenR{box.left - earR, box.top, box.right + earR, box.top + h * 0.46f};
                        D2D1_GRADIENT_STOP sStops[2] = {{0.0f, pal.specularTop}, {1.0f, WithAlpha(pal.specularTop, 0.0f)}};
                        ComPtr<ID2D1GradientStopCollection> sc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(sStops, 2, sc.Put()))) {
                            ComPtr<ID2D1LinearGradientBrush> sgb;
                            if (SUCCEEDED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({sheenR.left, sheenR.top}, {sheenR.left, sheenR.bottom}), sc.Get(), sgb.Put()))) {
                                dc_->FillRectangle(sheenR, sgb.Get());
                            }
                        }
                    }
                    if (ec < 0.35f && (pal.isGlass || m.hasSyncedWaves || (m.settings.pulseToMusic && m.media.hasSession && m.media.isPlaying && m.media.isMusic))) {
                        DrawWaveGlass(m, box);
                    }
                    dc_->PopLayer();
                } else {
                    FillLinearGradientGeometry(bodyGeo.Get(), box, pal.bgTop, pal.bgMid, pal.bgBot);
                }

                if (rimGeo) {
                    if (m.dragHover > 0.1f) {
                        brush_->SetColor(WithAlpha(accent, 0.92f));
                        dc_->DrawGeometry(rimGeo.Get(), brush_.Get(), 2.0f);
                    } else if (hb > 0.02f) {
                        brush_->SetColor(LerpCol(borderTopCol, neonCore, hb * 0.72f));
                        dc_->DrawGeometry(rimGeo.Get(), brush_.Get(), 1.25f + 0.55f * hb);
                    } else {
                        D2D1_GRADIENT_STOP bStops[2] = {{0.0f, borderTopCol}, {1.0f, pal.borderBot}};
                        ComPtr<ID2D1GradientStopCollection> bc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(bStops, 2, bc.Put()))) {
                            ComPtr<ID2D1LinearGradientBrush> bgb;
                            if (SUCCEEDED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({box.left, box.top}, {box.left, box.bottom}), bc.Get(), bgb.Put()))) {
                                dc_->DrawGeometry(rimGeo.Get(), bgb.Get(), 1.2f);
                            }
                        }
                    }
                }
            }
        } else {
            float radius = (baseH * 0.5f) + (25.0f - baseH * 0.5f) * ec;
            if (shFade > 0.02f) {
                FillRoundRect({box.left - 3, box.top - 1, box.right + 3, box.bottom + 6 * shFade}, radius + 3, D2D1::ColorF(0, 0, 0, (pal.isLight ? 0.15f : 0.26f) * shFade));
                FillRoundRect({box.left - 1, box.top, box.right + 1, box.bottom + 2 * shFade}, radius + 1, D2D1::ColorF(0, 0, 0, (pal.isLight ? 0.20f : 0.34f) * shFade));
            }

            float beatGlow = (m.settings.pulseToMusic && m.media.hasSession && m.media.isPlaying) ? std::clamp(m.media.beatEnergy, 0.0f, 1.0f) : 0.0f;
            float auraK = 0.22f + beatGlow * 0.60f + hb * 0.45f;
            StrokeRoundRect(box, radius, WithAlpha(accent, (pal.isLight ? 0.10f : 0.16f) * auraK), 7.0f + hb * 2.0f);
            StrokeRoundRect(box, radius, WithAlpha(accent, (pal.isLight ? 0.18f : 0.30f) * auraK), 3.6f + hb * 1.0f);

            if (SUCCEEDED(d2dFactory_->CreateRoundedRectangleGeometry(D2D1::RoundedRect(box, radius, radius), pillGeo.Put()))) {
                activeClipGeo = pillGeo.Get();
                activeClipBounds = box;
                if (clipLayer_) {
                    dc_->PushLayer(D2D1::LayerParameters(box, pillGeo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), clipLayer_.Get());
                    FillLinearGradientGeometry(pillGeo.Get(), box, pal.bgTop, pal.bgMid, pal.bgBot);

                    bool useLocalArt = !m.liveThemeSynced && m.media.hasSession && m.media.isMusic && hasArtAccent_ && m.media.isPlaying;
                    float baseGlowAlpha = m.hasFluidicWallTheme ? std::min(pal.accentGlow.a, pal.isLight ? 0.16f : 0.22f)
                                                                : std::max(pal.accentGlow.a, pal.isLight ? 0.18f : 0.30f);
                    float beatBoost = beatGlow * (pal.isLight ? 0.08f : 0.12f);
                    D2D1_COLOR_F glowBase = useLocalArt ? artAccent_ : accent;
                    D2D1_COLOR_F glowCol = WithAlpha(glowBase, std::min(0.42f, baseGlowAlpha + beatBoost));
                    D2D1_GRADIENT_STOP gStops[2] = {{0.0f, glowCol}, {1.0f, WithAlpha(glowCol, 0.0f)}};
                    ComPtr<ID2D1GradientStopCollection> gc;
                    if (SUCCEEDED(dc_->CreateGradientStopCollection(gStops, 2, gc.Put()))) {
                        ComPtr<ID2D1RadialGradientBrush> rgb;
                        if (SUCCEEDED(dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({box.left + w * 0.22f, box.top + h * 0.42f}, {0, 0}, w * 0.55f, std::max(50.0f, h * 0.75f)), gc.Get(), rgb.Put()))) {
                            dc_->FillRectangle(box, rgb.Get());
                        }
                    }

                    if (hb > 0.02f) {
                        float spotR = (ec > 0.25f) ? 140.0f : 86.0f;
                        D2D1_GRADIENT_STOP nStops[2] = {{0.0f, WithAlpha(neonCore, (pal.isLight ? 0.18f : 0.24f) * hb)}, {1.0f, WithAlpha(neonCore, 0.0f)}};
                        ComPtr<ID2D1GradientStopCollection> nc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(nStops, 2, nc.Put()))) {
                            ComPtr<ID2D1RadialGradientBrush> nrgb;
                            if (SUCCEEDED(dc_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(m.mousePos, {0, 0}, spotR, spotR * 0.72f), nc.Get(), nrgb.Put()))) {
                                dc_->FillRectangle(box, nrgb.Get());
                            }
                        }
                    }

                    if (pal.isGlass) {
                        D2D1_RECT_F sheenR{box.left, box.top, box.right, box.top + h * 0.45f};
                        D2D1_GRADIENT_STOP sStops[2] = {{0.0f, pal.specularTop}, {1.0f, WithAlpha(pal.specularTop, 0.0f)}};
                        ComPtr<ID2D1GradientStopCollection> sc;
                        if (SUCCEEDED(dc_->CreateGradientStopCollection(sStops, 2, sc.Put()))) {
                            ComPtr<ID2D1LinearGradientBrush> sgb;
                            if (SUCCEEDED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({sheenR.left, sheenR.top}, {sheenR.left, sheenR.bottom}), sc.Get(), sgb.Put()))) {
                                dc_->FillRectangle(sheenR, sgb.Get());
                            }
                        }
                    }
                    if (ec < 0.35f && (pal.isGlass || m.hasSyncedWaves || (m.settings.pulseToMusic && m.media.hasSession && m.media.isPlaying && m.media.isMusic))) {
                        DrawWaveGlass(m, box);
                    }
                    dc_->PopLayer();
                } else {
                    FillLinearGradientGeometry(pillGeo.Get(), box, pal.bgTop, pal.bgMid, pal.bgBot);
                }

                if (m.dragHover > 0.1f) {
                    StrokeRoundRect(box, radius, WithAlpha(accent, 0.92f), 2.0f);
                } else if (hb > 0.02f) {
                    StrokeRoundRect(box, radius, LerpCol(borderTopCol, neonCore, hb * 0.72f), 1.25f + 0.55f * hb);
                } else {
                    D2D1_GRADIENT_STOP bStops[2] = {{0.0f, borderTopCol}, {1.0f, pal.borderBot}};
                    ComPtr<ID2D1GradientStopCollection> bc;
                    if (SUCCEEDED(dc_->CreateGradientStopCollection(bStops, 2, bc.Put()))) {
                        ComPtr<ID2D1LinearGradientBrush> bgb;
                        if (SUCCEEDED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({box.left, box.top}, {box.left, box.bottom}), bc.Get(), bgb.Put()))) {
                            dc_->DrawRoundedRectangle(D2D1::RoundedRect(box, radius, radius), bgb.Get(), 1.2f);
                        }
                    }
                }
            }
        }

        // Smooth S-curve cross-fade & scaled fixed-layout morph so controls never squish during open/close
        auto smooth01 = [](float t) {
            t = std::clamp(t, 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        float collapsedAlpha = smooth01(1.0f - ec / 0.30f) * smooth01(1.0f - tk / 0.40f);
        float sliverAlpha = smooth01((tk - 0.35f) / 0.55f) * smooth01(1.0f - ec / 0.25f);
        float expandedAlpha = smooth01((ec - 0.34f) / 0.54f);

        if (sliverAlpha > 0.02f) {
            bool pushed = false;
            if (sliverAlpha < 0.99f && contentLayer_) {
                dc_->PushLayer(D2D1::LayerParameters(box, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                     D2D1::IdentityMatrix(), sliverAlpha), contentLayer_.Get());
                pushed = true;
            }
            DrawTuckedSliver(m, box);
            if (pushed) dc_->PopLayer();
        }

        if (collapsedAlpha > 0.02f) {
            bool pushed = false;
            if (collapsedAlpha < 0.99f && contentLayer_) {
                dc_->PushLayer(D2D1::LayerParameters(box, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                     D2D1::IdentityMatrix(), collapsedAlpha), contentLayer_.Get());
                pushed = true;
            }
            if (m.isStripMode) DrawStrip(m, box);
            else DrawCollapsed(m, box);
            if (pushed) dc_->PopLayer();
        }

        if (expandedAlpha > 0.015f) {
            bool isSettled = (ec > 0.985f && std::fabs(e - 1.0f) < 0.015f);
            float panelCx = (box.left + box.right) * 0.5f;
            float panelTop = bottomAnchor ? (box.bottom - 280.0f) : box.top;
            D2D1_RECT_F virtualPanel = isSettled
                ? box
                : D2D1_RECT_F{panelCx - 300.0f, panelTop, panelCx + 300.0f, panelTop + 280.0f};
            D2D1_POINT_2F anchorPt{panelCx, bottomAnchor ? box.bottom : box.top};
            float sc = isSettled ? 1.0f : std::clamp(w / 600.0f, 0.72f, 1.02f);
            D2D1::Matrix3x2F xform = (sc < 0.999f) ? D2D1::Matrix3x2F::Scale(sc, sc, anchorPt) : D2D1::Matrix3x2F::Identity();

            bool pushed = false;
            if ((!isSettled || expandedAlpha < 0.99f) && contentLayer_) {
                dc_->PushLayer(D2D1::LayerParameters(activeClipBounds, activeClipGeo, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                     D2D1::IdentityMatrix(), expandedAlpha), contentLayer_.Get());
                pushed = true;
            }
            if (sc < 0.999f) {
                dc_->SetTransform(xform);
                DrawExpanded(m, virtualPanel);
                dc_->SetTransform(D2D1::IdentityMatrix());
            } else {
                DrawExpanded(m, virtualPanel);
            }
            if (pushed) dc_->PopLayer();
        }
    }

    // Drive hover tooltip dynamically for expanded interactive controls
    if (m.settings.showHoverTooltips && ec > 0.85f) {
        auto hovHz = HitTest(m.mousePos.x, m.mousePos.y);
        const wchar_t* tipLbl = nullptr;
        switch (hovHz.action) {
            case HitAction::MediaPrev: tipLbl = L"Previous Track"; break;
            case HitAction::MediaPlayPause: tipLbl = m.media.isPlaying ? L"Pause" : L"Play"; break;
            case HitAction::MediaNext: tipLbl = L"Next Track"; break;
            case HitAction::MediaMute: tipLbl = m.media.masterMuted ? L"Unmute Volume" : L"Mute Volume"; break;
            case HitAction::MicToggle: tipLbl = m.media.micMuted ? L"Unmute Mic" : L"Mute Mic"; break;
            case HitAction::CycleOutput: tipLbl = L"Switch Audio Output"; break;
            case HitAction::ToggleLyrics: tipLbl = m.showLyrics ? L"Show Cover" : L"Show Lyrics"; break;
            case HitAction::ToggleMirror: tipLbl = m.mirrorActive ? L"Stop Camera Mirror" : L"Open Camera Mirror"; break;
            case HitAction::QuickAction: tipLbl = (hovHz.payload == 0) ? L"Open Explorer" : ((hovHz.payload == 1) ? L"Windows Settings" : L"Screen Snip"); break;
            case HitAction::RefreshWeather: tipLbl = L"Refresh Weather"; break;
            case HitAction::EditTodoStart: tipLbl = L"Type New To-Do"; break;
            case HitAction::AddTodoFromClip: tipLbl = L"Add Clipboard to To-Dos"; break;
            case HitAction::PasteNoteFromClip: tipLbl = L"Paste Clipboard to Note"; break;
            case HitAction::ShelfTogglePhone: tipLbl = L"Phone Drop Wi-Fi"; break;
            case HitAction::ShelfPasteImg: tipLbl = L"Paste Image to Shelf"; break;
            case HitAction::ShelfExportPdf: tipLbl = L"Export Shelf to PDF"; break;
            case HitAction::ShelfClear: tipLbl = L"Clear Shelf"; break;
            case HitAction::ClipClear: tipLbl = L"Clear Clipboard History"; break;
            case HitAction::TimerStartPause: tipLbl = m.timer.running ? L"Pause Timer" : L"Start Timer"; break;
            case HitAction::TimerReset: tipLbl = L"Reset Timer"; break;
            default: break;
        }
        if (tipLbl) {
            if (hovHz.action != lastHoverAction_ || hovHz.payload != lastHoverPayload_ || !tooltip_.visible) {
                lastHoverAction_ = hovHz.action;
                lastHoverPayload_ = hovHz.payload;
                ShowTooltip(tipLbl, hovHz.rect);
            }
        } else if (lastHoverAction_ != HitAction::None || tooltip_.visible) {
            lastHoverAction_ = HitAction::None;
            lastHoverPayload_ = 0;
            HideTooltip();
        }
    } else if (tooltip_.visible) {
        lastHoverAction_ = HitAction::None;
        HideTooltip();
    }

    // Render tooltips if enabled
    if (m.settings.showHoverTooltips && tooltip_.visible && tooltip_.alpha > 0.01f) {
        float estW = std::clamp(static_cast<float>(tooltip_.text.size()) * 6.4f + 18.0f, 64.0f, 190.0f);
        float cx = std::clamp((tooltip_.rect.left + tooltip_.rect.right) * 0.5f, box.left + estW * 0.5f + 8.0f, box.right - estW * 0.5f - 8.0f);
        float ty = tooltip_.rect.top - 22.0f;
        if (ty < box.top + 4.0f) ty = tooltip_.rect.bottom + 4.0f;
        D2D1_RECT_F tipRect{cx - estW * 0.5f, ty, cx + estW * 0.5f, ty + 18.0f};
        FillRoundRect(tipRect, 6.0f, WithAlpha(pal.bgBot, tooltip_.alpha * 0.95f));
        StrokeRoundRect(tipRect, 6.0f, WithAlpha(pal.borderTop, tooltip_.alpha * 0.55f), 1.0f);
        DrawTextStr(tooltip_.text, fmtMicro_, {tipRect.left + 6, tipRect.top, tipRect.right - 6, tipRect.bottom}, WithAlpha(pal.textPrimary, tooltip_.alpha));
    }

    // Render press feedback
    if (m.settings.enablePressFeedback && pressFeedback_.active && pressFeedback_.progress > 0.0f) {
        float scale = 1.0f + pressFeedback_.progress * 0.08f;
        float cx = (pressFeedback_.rect.left + pressFeedback_.rect.right) * 0.5f;
        float cy = (pressFeedback_.rect.top + pressFeedback_.rect.bottom) * 0.5f;
        float w = (pressFeedback_.rect.right - pressFeedback_.rect.left) * scale;
        float h = (pressFeedback_.rect.bottom - pressFeedback_.rect.top) * scale;
        D2D1_RECT_F pressRect{cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f};
        D2D1_COLOR_F pressColor = LerpCol(accent, D2D1::ColorF(1, 1, 1, 1), 0.6f);
        FillRoundRect(pressRect, 8.0f, WithAlpha(pressColor, pressFeedback_.progress * 0.25f));
        StrokeRoundRect(pressRect, 8.0f, WithAlpha(pressColor, pressFeedback_.progress * 0.6f), 1.5f);
    }

    HRESULT hr = dc_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        CreateDeviceResources();
        return;
    }

    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    POINT dstPt{wr.left, wr.top};
    POINT srcPt{0, 0};
    SIZE sz{physW_, physH_};
    BYTE winAlpha = static_cast<BYTE>(std::clamp(std::lround(255.0f * m.settings.stealthOpacity), 70L, 255L));
    BLENDFUNCTION bf{AC_SRC_OVER, 0, winAlpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &dstPt, &sz, memDc_, &srcPt, 0, &bf, ULW_ALPHA);
}
void IslandRenderer::DrawWaveGlass(const RenderModel& m, const D2D1_RECT_F& box)
{
    if (!dc_ || !d2dFactory_) return;

    const float sw = box.right - box.left;
    const float sh = box.bottom - box.top;
    if (sw <= 4.0f || sh <= 4.0f) return;

    const float animSec = static_cast<float>(std::fmod(m.animTimeSec, 43200.0));
    const float collapsedAmt = 1.0f - std::clamp(m.expandProgress, 0.0f, 1.0f);
    const float waveT = std::clamp(1.0f - std::clamp(m.expandProgress, 0.0f, 1.0f) / 0.35f, 0.0f, 1.0f);
    const float visMul = waveT * waveT * (3.0f - 2.0f * waveT);
    if (visMul < 0.01f) return;

    const float rawBeat = std::clamp(m.hasSyncedWaves ? m.syncedBeat : m.media.beatEnergy, 0.0f, 1.0f);
    const float* rawSpec = m.hasSyncedWaves ? m.syncedSpectrum : m.media.spectrum.data();
    const float rawMix = m.hasSyncedWaves ? std::clamp(m.syncedAudioBlend, 0.0f, 1.0f)
                                          : ((m.media.hasSession && m.media.isPlaying) ? 1.0f : 0.0f);
    float dt = std::clamp(m.dtSec, 0.004f, 0.05f);
    float atkK = 1.0f - std::exp(-dt * 28.0f);
    float relK = 1.0f - std::exp(-dt * 8.5f);
    for (int b = 0; b < 6; ++b) {
        float target = std::clamp(rawSpec[b], 0.0f, 1.0f);
        smoothWaveSpec_[b] += (target - smoothWaveSpec_[b]) * ((target > smoothWaveSpec_[b]) ? atkK : relK);
    }
    smoothWaveBeat_ += (rawBeat - smoothWaveBeat_) * ((rawBeat > smoothWaveBeat_) ? (1.0f - std::exp(-dt * 32.0f)) : (1.0f - std::exp(-dt * 9.0f)));
    smoothWaveMix_  += (rawMix - smoothWaveMix_) * (1.0f - std::exp(-dt * ((rawMix > smoothWaveMix_) ? 7.5f : 4.2f)));

    float roundedSpec[6]{};
    for (int b = 0; b < 6; ++b) {
        float prev = smoothWaveSpec_[std::max(0, b - 1)];
        float next = smoothWaveSpec_[std::min(5, b + 1)];
        roundedSpec[b] = 0.18f * prev + 0.64f * smoothWaveSpec_[b] + 0.18f * next;
    }

    const float beat = smoothWaveBeat_;
    const float* spec = roundedSpec;
    const float mix = smoothWaveMix_;
    float beatPulse = 1.0f + std::clamp(beat * 0.92f, 0.0f, 0.68f);

    auto liftWaveCol = [](D2D1_COLOR_F c) {
        float lum = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
        float mx = std::max({c.r, c.g, c.b});
        if (mx > 0.04f && lum < 0.56f) {
            float k = std::min(1.85f, 0.58f / std::max(0.20f, lum));
            c.r = std::min(1.0f, c.r * k);
            c.g = std::min(1.0f, c.g * k);
            c.b = std::min(1.0f, c.b * k);
        }
        lum = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
        if (lum < 0.42f) {
            float lift = std::clamp((0.46f - lum) * 0.45f, 0.06f, 0.18f);
            c = LerpCol(c, {1.0f, 1.0f, 1.0f, 1.0f}, lift);
        }
        return c;
    };

    D2D1_COLOR_F rimL = liftWaveCol(m.adaptiveAccent);
    D2D1_COLOR_F secRaw = (m.adaptiveSecondary.a > 0.05f) ? m.adaptiveSecondary : smoothPal_.accent;
    D2D1_COLOR_F rimR = liftWaveCol(secRaw);
    if (std::fabs(rimL.r - rimR.r) + std::fabs(rimL.g - rimR.g) + std::fabs(rimL.b - rimR.b) < 0.30f) {
        rimR = {std::min(1.0f, rimL.g * 0.45f + 0.48f),
                std::min(1.0f, rimL.b * 0.55f + 0.42f),
                std::min(1.0f, rimL.r * 0.40f + 0.58f), 1.0f};
    }
    D2D1_COLOR_F colL = LerpCol(rimL, {1.0f, 1.0f, 1.0f, 1.0f}, 0.04f);
    D2D1_COLOR_F colR = LerpCol(rimR, {0.96f, 0.99f, 1.0f, 1.0f}, 0.06f);

    struct RibbonDef {
        float baseFrac, ampFrac, cycles, speed, phaseOffset;
        bool reverseSpec;
        float specRiseFrac, fillAlpha, crestAlpha;
    };
    float ampScale = 0.58f + 0.42f * collapsedAmt;
    RibbonDef ribbons[3] = {
        {0.46f + (1.0f - collapsedAmt) * 0.26f, 0.17f * ampScale * beatPulse, 1.75f, 1.32f, 0.0f, false, 0.62f * ampScale, 0.36f, 0.48f},
        {0.36f + (1.0f - collapsedAmt) * 0.28f, 0.14f * ampScale * beatPulse, 2.35f, -1.02f, 1.7f, true, 0.52f * ampScale, 0.26f, 0.38f},
        {0.41f + (1.0f - collapsedAmt) * 0.26f, 0.11f * ampScale * beatPulse, 3.10f, 1.68f, 3.2f, false, 0.46f * ampScale, 0.18f, 0.30f},
    };

    auto drawWaveRibbon = [&](float baseFrac, float ampFrac, float cycles, float speed, float phaseOffset,
                              bool reverseSpec, float specRiseFrac,
                              int idx, D2D1_COLOR_F cL, D2D1_COLOR_F cR, float fillAlpha, float crestAlpha) {
        ComPtr<ID2D1PathGeometry> waveFill, waveCrest;
        ComPtr<ID2D1GeometrySink> fSink, cSink;
        if (FAILED(d2dFactory_->CreatePathGeometry(waveFill.Put())) || FAILED(waveFill->Open(fSink.Put())) ||
            FAILED(d2dFactory_->CreatePathGeometry(waveCrest.Put())) || FAILED(waveCrest->Open(cSink.Put())))
            return;

        const int segs = 44;
        std::vector<D2D1_POINT_2F> pts(static_cast<size_t>(segs) + 1);
        for (int i = 0; i <= segs; i++) {
            float t = static_cast<float>(i) / static_cast<float>(segs);
            float ang = t * cycles * 6.2831853f + animSec * speed + phaseOffset;
            float calmOff = std::sin(ang) * (sh * ampFrac) +
                            std::cos(ang * 0.50f - animSec * speed * 0.35f) * (sh * ampFrac * 0.32f);
            float calmCoord = sh * baseFrac + calmOff;

            float coord = calmCoord;
            if (mix > 0.005f) {
                float pos = std::clamp(reverseSpec ? (1.0f - t) : t, 0.0f, 1.0f) * 5.0f;
                int i0 = std::clamp(static_cast<int>(pos), 0, 5);
                int i1 = std::min(5, i0 + 1);
                float f = pos - static_cast<float>(i0);
                float s = 0.5f - 0.5f * std::cos(f * 3.14159265f);
                float sb = std::clamp(spec[i0] + (spec[i1] - spec[i0]) * s, 0.0f, 1.0f);
                float specRipple = std::sin(t * 6.2831853f * 1.35f + animSec * (speed * 0.95f) + phaseOffset) * (sh * (0.025f + 0.042f * sb));
                float beatLift = sh * beat * 0.19f;
                float activeCoord = sh * (baseFrac + 0.25f)
                                  + calmOff * (0.38f + 0.32f * beat)
                                  - sb * (sh * specRiseFrac * 1.10f)
                                  - beatLift
                                  + specRipple;
                coord = calmCoord + (activeCoord - calmCoord) * mix;
            }
            coord = std::clamp(coord, sh * 0.045f, sh * 0.955f);
            pts[i] = D2D1_POINT_2F{box.left + t * sw, box.top + coord};
        }

        fSink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
        cSink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
        for (int i = 0; i < segs; i++) {
            const D2D1_POINT_2F& p0 = pts[std::max(0, i - 1)];
            const D2D1_POINT_2F& p1 = pts[i];
            const D2D1_POINT_2F& p2 = pts[i + 1];
            const D2D1_POINT_2F& p3 = pts[std::min(segs, i + 2)];
            D2D1_POINT_2F cp1{p1.x + (p2.x - p0.x) / 6.0f, p1.y + (p2.y - p0.y) / 6.0f};
            D2D1_POINT_2F cp2{p2.x - (p3.x - p1.x) / 6.0f, p2.y - (p3.y - p1.y) / 6.0f};
            D2D1_BEZIER_SEGMENT bez = D2D1::BezierSegment(cp1, cp2, p2);
            fSink->AddBezier(bez);
            cSink->AddBezier(bez);
        }
        fSink->AddLine({box.right + 2.0f, box.bottom + 2.0f});
        fSink->AddLine({box.left - 2.0f, box.bottom + 2.0f});
        fSink->EndFigure(D2D1_FIGURE_END_CLOSED);
        cSink->EndFigure(D2D1_FIGURE_END_OPEN);
        fSink->Close();
        cSink->Close();

        float effFill = fillAlpha * visMul;
        float effCrest = crestAlpha * visMul;

        WaveRibbonCache& cache = waveCache_[idx];
        bool needRecreate = !cache.ready ||
                            cache.box.left != box.left || cache.box.top != box.top ||
                            cache.box.right != box.right || cache.box.bottom != box.bottom ||
                            cache.colL.r != cL.r || cache.colL.g != cL.g || cache.colL.b != cL.b ||
                            cache.colR.r != cR.r || cache.colR.g != cR.g || cache.colR.b != cR.b ||
                            std::fabs(cache.fillAlpha - effFill) > 0.002f;
        if (needRecreate) {
            cache.stops.Reset();
            cache.brush.Reset();
            D2D1_COLOR_F cA = {cL.r, cL.g, cL.b, std::clamp(effFill, 0.05f, 0.48f)};
            D2D1_COLOR_F cB = {cR.r, cR.g, cR.b, std::clamp(effFill * 0.90f, 0.04f, 0.42f)};
            D2D1_GRADIENT_STOP wStops[2] = {{0.0f, cA}, {1.0f, cB}};
            if (FAILED(dc_->CreateGradientStopCollection(wStops, 2, cache.stops.Put()))) {
                cache.ready = false;
                return;
            }
            D2D1_POINT_2F g0 = {box.left, box.top};
            D2D1_POINT_2F g1 = {box.right, box.top};
            if (FAILED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(g0, g1),
                                                      cache.stops.Get(), cache.brush.Put()))) {
                cache.stops.Reset();
                cache.ready = false;
                return;
            }
            cache.box = box;
            cache.colL = cL;
            cache.colR = cR;
            cache.fillAlpha = effFill;
            cache.ready = true;
        }

        if (cache.brush) {
            dc_->FillGeometry(waveFill.Get(), cache.brush.Get());
        }

        if (effCrest > 0.01f) {
            float cPulse = 0.86f + 0.56f * beat;
            D2D1_COLOR_F midCol = LerpCol(cL, cR, 0.5f);
            brush_->SetColor(D2D1::ColorF(midCol.r, midCol.g, midCol.b, std::clamp(effCrest * 0.44f * cPulse, 0.08f, 0.52f)));
            dc_->DrawGeometry(waveCrest.Get(), brush_.Get(), 2.8f + 0.88f * beat);
            D2D1_COLOR_F hiCol = LerpCol(midCol, {1.0f, 1.0f, 1.0f, 1.0f}, 0.17f + 0.15f * beat);
            brush_->SetColor(D2D1::ColorF(hiCol.r, hiCol.g, hiCol.b, std::clamp(effCrest * 0.62f * cPulse, 0.14f, 0.74f)));
            dc_->DrawGeometry(waveCrest.Get(), brush_.Get(), 1.35f + 0.76f * beat);
        }
    };

    drawWaveRibbon(ribbons[0].baseFrac, ribbons[0].ampFrac, ribbons[0].cycles, ribbons[0].speed,
                   ribbons[0].phaseOffset, ribbons[0].reverseSpec, ribbons[0].specRiseFrac,
                   0, colL, colR, ribbons[0].fillAlpha, ribbons[0].crestAlpha);
    drawWaveRibbon(ribbons[1].baseFrac, ribbons[1].ampFrac, ribbons[1].cycles, ribbons[1].speed,
                   ribbons[1].phaseOffset, ribbons[1].reverseSpec, ribbons[1].specRiseFrac,
                   1, colR, colL, ribbons[1].fillAlpha, ribbons[1].crestAlpha);
    drawWaveRibbon(ribbons[2].baseFrac, ribbons[2].ampFrac, ribbons[2].cycles, ribbons[2].speed,
                   ribbons[2].phaseOffset, ribbons[2].reverseSpec, ribbons[2].specRiseFrac,
                   2, LerpCol(LerpCol(colL, colR, 0.42f), {1.0f, 1.0f, 1.0f, 1.0f}, 0.08f),
                   LerpCol(LerpCol(colR, colL, 0.42f), {1.0f, 1.0f, 1.0f, 1.0f}, 0.08f),
                   ribbons[2].fillAlpha, ribbons[2].crestAlpha);

    // Subtle caustic shimmer sweep matching FluidicWall
    float causticFade = (mix > 0.005f) ? (1.0f - 0.35f * mix) : 1.0f;
    float sweep = std::fmod(animSec * 0.22f, 1.85f) - 0.42f;
    float cxSweep = box.left + sweep * sw;
    float halfBand = std::max(44.0f, sw * 0.22f);
    D2D1_GRADIENT_STOP caStops[3] = {
        {0.0f, D2D1::ColorF(1, 1, 1, 0.0f)},
        {0.5f, D2D1::ColorF(colL.r * 0.45f + 0.55f, colL.g * 0.45f + 0.55f, colL.b * 0.45f + 0.55f, 0.10f * visMul * causticFade)},
        {1.0f, D2D1::ColorF(1, 1, 1, 0.0f)}
    };
    ComPtr<ID2D1GradientStopCollection> caSc;
    if (SUCCEEDED(dc_->CreateGradientStopCollection(caStops, 3, caSc.Put()))) {
        ComPtr<ID2D1LinearGradientBrush> caBr;
        if (SUCCEEDED(dc_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({cxSweep - halfBand, box.top}, {cxSweep + halfBand, box.top + sh * 0.65f}),
                caSc.Get(), caBr.Put()))) {
            dc_->FillRectangle(box, caBr.Get());
        }
    }
}


void IslandRenderer::DrawTuckedSliver(const RenderModel& m, const D2D1_RECT_F& pill) {
    AddHit(pill, HitAction::ToggleExpand, 0);
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    float cy = (pill.top + pill.bottom) * 0.5f;
    float cx = (pill.left + pill.right) * 0.5f;

    // Subtle track & accent progress/pulse inside the 6px browser-safe sliver
    bool playingMusic = (m.media.hasSession && m.media.isPlaying && m.media.isMusic);
    if (playingMusic) {
        D2D1_RECT_F tr{pill.left + 14.0f, cy - 1.1f, pill.right - 14.0f, cy + 1.1f};
        FillRoundRect(tr, 1.1f, WithAlpha(accent, 0.24f));
        float pct = (m.media.durationSec > 0.5)
            ? static_cast<float>(std::clamp(m.media.positionSec / m.media.durationSec, 0.0, 1.0))
            : static_cast<float>(0.5 + 0.35 * std::sin(m.animTimeSec * 3.0));
        float fw = std::max(8.0f, (tr.right - tr.left) * pct);
        FillRoundRect({tr.left, tr.top, tr.left + fw, tr.bottom}, 1.1f, WithAlpha(accent, 0.92f));
    } else {
        float pulse = 0.55f + 0.30f * static_cast<float>(std::sin(m.animTimeSec * 2.2));
        FillRoundRect({cx - 18.0f, cy - 1.0f, cx + 18.0f, cy + 1.0f}, 1.0f,
                      WithAlpha(LerpCol(pal.textPrimary, accent, 0.35f), pulse));
    }

    if (m.media.micActive) {
        brush_->SetColor(smoothPal_.statusOk);
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 8.5f, cy}, 1.8f, 1.8f), brush_.Get());
    } else if (m.stats.ai.antigravityRunning) {
        brush_->SetColor(smoothPal_.statusAi);
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 8.5f, cy}, 1.8f, 1.8f), brush_.Get());
    }
}

void IslandRenderer::DrawStrip(const RenderModel& m, const D2D1_RECT_F& pill) {
    AddHit(pill, HitAction::ToggleExpand, 0);
    const ThemePalette& pal = smoothPal_;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int h12 = st.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t buf[96];
    swprintf_s(buf, L"%d:%02d %s  |  CPU %.0f%%  |  RAM %.0f%%  |  ↓%s",
               h12, st.wMinute, (st.wHour >= 12) ? L"PM" : L"AM",
               m.stats.cpuPercent, m.stats.ramPercent, FmtNet(m.stats.netDownKBps).c_str());
    DrawTextStr(buf, fmtMicro_, pill, pal.textSecondary);
}

void IslandRenderer::DrawCollapsed(const RenderModel& m, const D2D1_RECT_F& pill) {
    AddHit(pill, HitAction::ToggleExpand, 0);
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    float cy = (pill.top + pill.bottom) * 0.5f;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    int h12 = st.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t clockBuf[24];
    swprintf_s(clockBuf, L"%d:%02d %s", h12, st.wMinute, (st.wHour >= 12) ? L"PM" : L"AM");

    // Micro-pill mode: ultra-compact pill showing only essential info
    if (m.settings.compactPill) {
        bool hasArt = (m.media.hasSession && m.media.isPlaying && albumArt_);
        if (hasArt) {
            float artSide = 16.0f;
            D2D1_RECT_F artR{pill.left + 12, cy - artSide * 0.5f, pill.left + 12 + artSide, cy + artSide * 0.5f};
            DrawRoundedBitmap(albumArt_.Get(), artR, 4.0f);
            AddHit(artR, HitAction::MediaPlayPause, 0);
            DrawTextStr(clockBuf, fmtCenterBold_, {artR.right + 6, pill.top + 4, pill.right - 12, pill.bottom}, pal.textPrimary);
        } else {
            DrawTextStr(clockBuf, fmtCenterBold_, {pill.left + 10, pill.top + 4, pill.right - 10, pill.bottom}, pal.textPrimary);
        }
        return;
    }

    // Cover art thumbnail on collapsed pill
    float artSide = m.settings.compactPill ? 17.0f : 20.0f;
    D2D1_RECT_F artR{pill.left + 13, cy - artSide * 0.5f, pill.left + 13 + artSide, cy + artSide * 0.5f};
    if (m.media.hasSession && m.media.isPlaying && m.media.isMusic) {
        if (albumArt_) {
            DrawRoundedBitmap(albumArt_.Get(), artR, 5.0f);
            StrokeRoundRect(artR, 5.0f, WithAlpha(pal.textPrimary, 0.25f), 0.8f);
        } else {
            FillRoundRect(artR, 5.0f, WithAlpha(accent, 0.24f));
            DrawIconPlay(artR, accent);
        }
        if (IsHovered(artR, m.mousePos)) {
            FillRoundRect(artR, 5.0f, D2D1::ColorF(0, 0, 0, 0.52f));
            DrawIconPause({artR.left + 3, artR.top + 3, artR.right - 3, artR.bottom - 3}, D2D1::ColorF(1, 1, 1, 0.95f));
        }
        AddHit(artR, HitAction::MediaPlayPause, 0);
    }

    if (m.aiState.askFirst.active) {
        D2D1_COLOR_F warnCol = D2D1::ColorF(0.98f, 0.72f, 0.28f, 1.0f);
        brush_->SetColor(warnCol);
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 16, cy}, 4.0f, 4.0f), brush_.Get());
        DrawTextStr(L"Ask: " + m.aiState.askFirst.title, fmtSmall_,
                    {pill.left + 25, pill.top, pill.right - 98, pill.bottom}, pal.textPrimary);
        D2D1_RECT_F yesB{pill.right - 92, cy - 10, pill.right - 50, cy + 10};
        D2D1_RECT_F noB{pill.right - 46, cy - 10, pill.right - 10, cy + 10};
        FillRoundRect(yesB, 8.0f, WithAlpha(D2D1::ColorF(0.24f, 0.88f, 0.58f, 1.0f), 0.35f));
        DrawTextStr(L"Yes", fmtMicro_, yesB, pal.textPrimary);
        AddHit(yesB, HitAction::AiAskFirstAccept, 0);
        FillRoundRect(noB, 8.0f, pal.pillBtnBg);
        DrawTextStr(L"No", fmtMicro_, noB, pal.textSecondary);
        AddHit(noB, HitAction::AiAskFirstDecline, 0);
        return;
    }

    if (m.aiState.phase == AssistantPhase::Listening || m.aiState.phase == AssistantPhase::Dictating) {
        bool dict = (m.aiState.phase == AssistantPhase::Dictating);
        D2D1_COLOR_F micCol = dict ? D2D1::ColorF(0.32f, 0.88f, 1.0f, 1.0f) : D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f);
        DrawIconMic({pill.left + 14, cy - 7, pill.left + 28, cy + 7}, false, micCol);
        DrawTextStr(dict ? L"Dictating..." : L"Listening...", fmtCenterBold_,
                    {pill.left + 32, pill.top, pill.right - 66, pill.bottom}, pal.textPrimary);
        float lv = std::clamp(m.aiState.voiceLevel, 0.08f, 1.0f);
        for (int b = 0; b < 5; ++b) {
            float bh = 4.0f + lv * (8.0f + 4.0f * std::sin(static_cast<float>(m.animTimeSec) * 14.0f + b));
            float bx = pill.right - 56.0f + b * 7.0f;
            FillRoundRect({bx, cy - bh * 0.5f, bx + 3.0f, cy + bh * 0.5f}, 1.5f, micCol);
        }
        return;
    }

    if (m.aiState.phase == AssistantPhase::Thinking || m.aiState.phase == AssistantPhase::HandsWorking) {
        float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(m.animTimeSec) * 7.0f);
        brush_->SetColor(WithAlpha(accent, pulse));
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 18, cy}, 4.5f, 4.5f), brush_.Get());
        DrawTextStr(m.aiState.phase == AssistantPhase::HandsWorking ? L"Hands working..." : L"Thinking...",
                    fmtCenterBold_, {pill.left + 28, pill.top, pill.right - 14, pill.bottom}, pal.textPrimary);
        return;
    }

    if (m.morningBannerActive) {
        DrawTextStr(L"Morning Brief ready", fmtSmall_, {pill.left + 16, pill.top, pill.right - 104, pill.bottom}, pal.textPrimary);
        D2D1_RECT_F runB{pill.right - 98, cy - 10, pill.right - 52, cy + 10};
        D2D1_RECT_F skipB{pill.right - 48, cy - 10, pill.right - 10, cy + 10};
        FillRoundRect(runB, 8.0f, WithAlpha(accent, 0.35f));
        DrawTextStr(L"Run", fmtMicro_, runB, pal.textPrimary);
        AddHit(runB, HitAction::AiRunMorning, 0);
        FillRoundRect(skipB, 8.0f, pal.pillBtnBg);
        DrawTextStr(L"Skip", fmtMicro_, skipB, pal.textSecondary);
        AddHit(skipB, HitAction::AiSkipMorning, 0);
        return;
    }

    if (m.dragHover > 0.05f) {
        DrawTextStr(L"Drop files onto Shelf", fmtCenterBold_, pill, accent);
        return;
    }

    if (m.btToast > 0.05f && !m.btToastText.empty()) {
        brush_->SetColor(D2D1::ColorF(0.32f, 0.86f, 1.0f, 1.0f));
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 18, cy}, 4.0f, 4.0f), brush_.Get());
        DrawTextStr(m.btToastText, fmtCenterBold_, {pill.left + 26, pill.top, pill.right - 12, pill.bottom}, pal.textPrimary);
        return;
    }

    if (m.micToast > 0.05f) {
        D2D1_COLOR_F mc = m.media.micMuted ? D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f) : D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f);
        DrawIconMic({pill.left + 22, cy - 8, pill.left + 40, cy + 8}, m.media.micMuted, mc);
        DrawTextStr(m.media.micMuted ? L"Microphone Muted" : L"Microphone Live", fmtCenterBold_,
                    {pill.left + 44, pill.top, pill.right - 14, pill.bottom}, pal.textPrimary);
        return;
    }

    if (m.notifBannerAlpha > 0.05f && !m.activeNotif.title.empty()) {
        float na = std::clamp(m.notifBannerAlpha, 0.0f, 1.0f);
        D2D1_COLOR_F nc = accent;
        nc.a = na;
        brush_->SetColor(nc);
        dc_->FillEllipse(D2D1::Ellipse({pill.left + 16, cy}, 4.0f, 4.0f), brush_.Get());
        std::wstring msg = m.activeNotif.appName.empty() ? m.activeNotif.title : (m.activeNotif.appName + L": " + m.activeNotif.title);
        if (m.notifUnreadCount > 1) msg += L" (+" + std::to_wstring(m.notifUnreadCount - 1) + L")";
        D2D1_RECT_F bodyR{pill.left + 24, pill.top, pill.right - 28, pill.bottom};
        DrawTextStr(msg, fmtSmall_, bodyR, WithAlpha(pal.textPrimary, na));
        AddHit(bodyR, HitAction::NotifActivate, 0);
        D2D1_RECT_F xR{pill.right - 26, pill.top + 4, pill.right - 8, pill.bottom - 4};
        DrawTextStr(L"×", fmtCenterBold_, xR, WithAlpha(pal.textMuted, na));
        AddHit(xR, HitAction::NotifDismiss, 0);
        return;
    }

    if (m.settings.volumeVisualization && m.brightnessToast > 0.05f && m.scrollOverlayAlpha < 0.02f) {
        // Handled smoothly by scrollOverlayAlpha path below
    }

    float ov = std::clamp(m.scrollOverlayAlpha, 0.0f, 1.0f);
    float baseContentAlpha = 1.0f - ov;

    bool musicPlaying = (m.media.hasSession && m.media.isPlaying && m.media.isMusic);

    if (baseContentAlpha > 0.015f) {
        bool pushedBase = false;
        if (baseContentAlpha < 0.99f && contentLayer_) {
            dc_->PushLayer(D2D1::LayerParameters(pill, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), baseContentAlpha), contentLayer_.Get());
            pushedBase = true;
        }

        // Cover art thumbnail on collapsed pill
        float artSide = m.settings.compactPill ? 17.0f : 20.0f;
        D2D1_RECT_F artR{pill.left + 13, cy - artSide * 0.5f, pill.left + 13 + artSide, cy + artSide * 0.5f};
        if (musicPlaying) {
            if (albumArt_) {
                DrawRoundedBitmap(albumArt_.Get(), artR, 5.0f);
                StrokeRoundRect(artR, 5.0f, WithAlpha(pal.textPrimary, 0.25f), 0.8f);
            } else {
                FillRoundRect(artR, 5.0f, WithAlpha(accent, 0.24f));
                DrawIconPlay(artR, accent);
            }
            if (ov < 0.25f) {
                if (IsHovered(artR, m.mousePos)) {
                    FillRoundRect(artR, 5.0f, D2D1::ColorF(0, 0, 0, 0.52f));
                    DrawIconPause({artR.left + 3, artR.top + 3, artR.right - 3, artR.bottom - 3}, D2D1::ColorF(1, 1, 1, 0.95f));
                }
                AddHit(artR, HitAction::MediaPlayPause, 0);
            }
        }

        // Left: Mic live/mute indicator + Clock + Song name when music plays
        if (m.media.micActive || m.media.micMuted) {
            D2D1_COLOR_F mc = m.media.micMuted ? D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f) : D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f);
            DrawIconMic({pill.left + 10, cy - 6, pill.left + 24, cy + 6}, m.media.micMuted, mc);
        }
        if (m.settings.stealthMode) {
            brush_->SetColor(D2D1::ColorF(0.26f, 0.92f, 0.62f, 0.92f));
            dc_->FillEllipse(D2D1::Ellipse({pill.left + 8.0f, pill.top + 7.0f}, 2.3f, 2.3f), brush_.Get());
        }
        if (m.aiState.copilot.active) {
            float pulse = 0.55f + 0.45f * static_cast<float>(std::sin(m.animTimeSec * 5.0));
            brush_->SetColor(D2D1::ColorF(0.98f, 0.32f, 0.40f, pulse));
            dc_->FillEllipse(D2D1::Ellipse({pill.right - 8.0f, pill.top + 7.0f}, 2.6f, 2.6f), brush_.Get());
        }

        if (musicPlaying) {
            float songRight = pill.right - 52.0f;
            DrawTextStr(m.media.title.empty() ? L"Playing" : m.media.title, fmtCenter_, {pill.left + 40, pill.top, songRight, pill.bottom}, pal.textPrimary);
        } else {
            DrawTextStr(clockBuf, fmtCenter_, {pill.left + 28, pill.top, pill.left + 78, pill.bottom}, pal.textPrimary);
        }

        if (musicPlaying) {
            static constexpr int kCollapsedMap[5] = {0, 1, 2, 4, 5};
            float eqRight = pill.right - 12.0f;
            for (int b = 0; b < 5; b++) {
                float lvl = eqBars_[kCollapsedMap[b]];
                float bh = 3.0f + lvl * 14.0f;
                float bx = eqRight - b * 7.0f - 2.4f;
                D2D1_COLOR_F barCol = LerpCol(accent, pal.textPrimary, std::clamp(lvl * 0.35f, 0.0f, 0.35f));
                FillRoundRect({bx, cy - bh * 0.5f, bx + 2.4f, cy + bh * 0.5f}, 1.2f, barCol);
            }
        }

        if (m.timer.running) {
            std::wstring tStr = FmtTimeMMSS(m.timer.stopwatch ? m.timer.elapsedSec : m.timer.remainingSec);
            float ringX = musicPlaying ? pill.right - 56.0f : pill.right - 26.0f;
            DrawTextStr(tStr, fmtCenterBold_, {pill.left + 82, pill.top, ringX - 8.0f, pill.bottom}, accent);
            float pct = m.timer.stopwatch
                ? static_cast<float>(std::fmod(m.timer.elapsedSec, 60.0) / 60.0)
                : ((m.timer.totalSec > 0.1) ? static_cast<float>(m.timer.remainingSec / m.timer.totalSec) : 0.0f);
            DrawRing({ringX, cy}, 6.8f, 2.0f, pct, accent, pal.trackBg);
        } else if (!musicPlaying) {
            float sysTextRight = pill.right - 60.0f;
            if (m.stats.batteryPercent >= 0) {
                DrawIconBattery({pill.right - 66, cy - 6, pill.right - 46, cy + 6},
                                m.stats.batteryPercent, m.stats.batteryCharging, pal.textSecondary, pal.trackBg);
                wchar_t batBuf[16];
                swprintf_s(batBuf, L"%d%%", m.stats.batteryPercent);
                D2D1_COLOR_F batCol = m.stats.batteryCharging ? D2D1::ColorF(0.28f, 0.90f, 0.55f, 1.0f)
                                    : (m.stats.batteryPercent <= 20 ? D2D1::ColorF(0.98f, 0.35f, 0.35f, 1.0f) : pal.textSecondary);
                DrawTextStr(batBuf, fmtSmall_, {pill.right - 43, pill.top, pill.right - 12, pill.bottom}, batCol);
                sysTextRight = pill.right - 74.0f;
            } else {
                wchar_t ramBuf[16];
                swprintf_s(ramBuf, L"%.0f%%", m.stats.ramPercent);
                DrawTextStr(ramBuf, fmtSmall_, {pill.right - 50, pill.top, pill.right - 12, pill.bottom}, pal.textSecondary);
                sysTextRight = pill.right - 58.0f;
            }

            wchar_t sysBuf[48];
            if (m.weather.ready) {
                swprintf_s(sysBuf, L"%.0f° · CPU %.0f%%", m.weather.tempC, m.stats.cpuPercent);
            } else {
                swprintf_s(sysBuf, L"CPU %.0f%%", m.stats.cpuPercent);
            }
            DrawTextStr(sysBuf, fmtCenter_, {pill.left + 82, pill.top, sysTextRight, pill.bottom}, pal.textSecondary);
        }

        if (pushedBase) dc_->PopLayer();
    }

    if (ov > 0.015f) {
        bool pushedOv = false;
        if (ov < 0.99f && contentLayer_) {
            dc_->PushLayer(D2D1::LayerParameters(pill, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                 D2D1::IdentityMatrix(), ov), contentLayer_.Get());
            pushedOv = true;
        }

        bool isBright = m.scrollOverlayIsBright || (m.brightnessToast > m.volumeToast && m.brightnessToast > 0.05f);
        float shiftX = (1.0f - ov) * 4.0f;
        D2D1_RECT_F icoR{pill.left + 14.0f + shiftX, cy - 8.5f, pill.left + 32.0f + shiftX, cy + 8.5f};
        if (isBright) {
            DrawIconSun(icoR, accent);
        } else {
            DrawIconSpeaker(icoR, m.media.masterMuted, pal.textPrimary);
        }

        D2D1_RECT_F barBg{pill.left + 40.0f, cy - 7.0f, pill.right - 60.0f, cy + 7.0f};
        float barH = barBg.bottom - barBg.top;
        float barRad = barH * 0.5f;
        D2D1_COLOR_F trackFill = pal.isLight
            ? D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.18f)
            : D2D1::ColorF(0.03f, 0.05f, 0.11f, 0.72f);
        FillRoundRect(barBg, barRad, trackFill);
        StrokeRoundRect(barBg, barRad, WithAlpha(pal.borderTop, 0.28f), 0.9f);

        float valFrac = isBright ? std::clamp(m.brightnessVisual / 100.0f, 0.0f, 1.0f)
                                 : std::clamp(m.volumeVisual, 0.0f, 1.0f);
        float fillW = (barBg.right - barBg.left) * valFrac;
        if (fillW > 2.0f) {
            D2D1_RECT_F fillR{barBg.left, barBg.top, barBg.left + std::max(barH * 0.8f, fillW), barBg.bottom};
            fillR.right = std::min(fillR.right, barBg.right);
            D2D1_GRADIENT_STOP fStops[2] = {
                {0.0f, WithAlpha(accent, 0.92f)},
                {1.0f, LerpCol(accent, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), 0.28f)}
            };
            ComPtr<ID2D1GradientStopCollection> fSc;
            ComPtr<ID2D1LinearGradientBrush> fBr;
            if (SUCCEEDED(dc_->CreateGradientStopCollection(fStops, 2, fSc.Put())) &&
                SUCCEEDED(dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({fillR.left, cy}, {fillR.right, cy}),
                                                         fSc.Get(), fBr.Put()))) {
                dc_->FillRoundedRectangle(D2D1::RoundedRect(fillR, barRad, barRad), fBr.Get());
            } else {
                FillRoundRect(fillR, barRad, accent);
            }
        }

        wchar_t valBuf[24];
        if (isBright) {
            swprintf_s(valBuf, L"%d%%", m.brightnessPercent);
        } else if (m.media.masterMuted) {
            swprintf_s(valBuf, L"Muted");
        } else {
            swprintf_s(valBuf, L"%d%%", static_cast<int>(std::round(m.media.masterVolume * 100.0f)));
        }
        DrawTextStr(valBuf, fmtCenterBold_, {pill.right - 56.0f, pill.top, pill.right - 10.0f, pill.bottom}, pal.textPrimary);

        if (pushedOv) dc_->PopLayer();
    }
}

void IslandRenderer::DrawExpanded(const RenderModel& m, const D2D1_RECT_F& panel) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    float pad = 16.0f;
    float topPad = m.settings.dockedNotch ? 10.0f : 12.0f;

    static const wchar_t* kTabs[] = {L"Now", L"Media", L"Sys", L"Shelf", L"Clip", L"Timer", L"Notes", L"AI"};
    D2D1_RECT_F tabTrack{panel.left + pad, panel.top + topPad, panel.right - pad - 32.0f, panel.top + topPad + 28.0f};
    FillRoundRect(tabTrack, 14.0f, pal.tabTrackBg);
    StrokeRoundRect(tabTrack, 14.0f, pal.cardBorder, 1.0f);

    float innerW = (tabTrack.right - tabTrack.left - 6.0f) / static_cast<float>(IslandTab::Count);

    // Sliding liquid glass capsule behind active tab
    float pillX = tabTrack.left + 3.0f + std::clamp(m.tabPillPos, 0.0f, static_cast<float>(IslandTab::Count) - 1.0f) * innerW;
    D2D1_RECT_F activePillR{pillX, tabTrack.top + 3.0f, pillX + innerW, tabTrack.bottom - 3.0f};
    FillRoundRect(activePillR, 11.0f, pal.tabActiveBg);
    StrokeRoundRect(activePillR, 11.0f, WithAlpha(accent, pal.isLight ? 0.48f : 0.58f), 1.0f);
    FillRoundRect({(activePillR.left + activePillR.right) * 0.5f - 8.0f, activePillR.bottom - 2.2f,
                   (activePillR.left + activePillR.right) * 0.5f + 8.0f, activePillR.bottom - 0.6f}, 0.8f, accent);

    for (int i = 0; i < static_cast<int>(IslandTab::Count); i++) {
        D2D1_RECT_F tr{tabTrack.left + 3.0f + i * innerW, tabTrack.top + 3.0f,
                       tabTrack.left + 3.0f + (i + 1) * innerW, tabTrack.bottom - 3.0f};
        bool active = (static_cast<int>(m.activeTab) == i);
        bool hov = IsHovered(tr, m.mousePos);
        if (!active && hov) {
            FillRoundRect(tr, 11.0f, pal.pillBtnBg);
        }

        D2D1_COLOR_F fg = active ? pal.textPrimary : (hov ? pal.textSecondary : pal.textMuted);
        DrawTabGlyph(i, {tr.left + 6.0f, tr.top, tr.left + 19.0f, tr.bottom}, active ? accent : fg);
        DrawTextStr(kTabs[i], active ? fmtCenterBold_ : fmtCenter_, {tr.left + 17.0f, tr.top, tr.right - 2.0f, tr.bottom}, fg);
        AddHit(tr, HitAction::SelectTab, i);
    }

    D2D1_RECT_F closeBtn{panel.right - pad - 26.0f, tabTrack.top + 1.0f, panel.right - pad, tabTrack.bottom - 1.0f};
    FillRoundRect(closeBtn, 13.0f, IsHovered(closeBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(closeBtn, 13.0f, pal.cardBorder, 1.0f);
    DrawIconCollapse(closeBtn, pal.textSecondary);
    AddHit(closeBtn, HitAction::ToggleExpand, 0);

    float ec = std::clamp(m.expandProgress, 0.0f, 1.0f);
    if (ec < 0.33f) return;

    D2D1_RECT_F body{panel.left + pad, tabTrack.bottom + 10.0f, panel.right - pad, panel.bottom - 14.0f};
    bool pushedFade = false;
    if (m.tabFadeAlpha < 0.99f && clipLayer_) {
        dc_->PushLayer(D2D1::LayerParameters(body, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                             D2D1::IdentityMatrix(), std::clamp(m.tabFadeAlpha, 0.0f, 1.0f)),
                       clipLayer_.Get());
        pushedFade = true;
    }
    D2D1_MATRIX_3X2_F prevXform{};
    bool hasTransform = (std::fabs(m.tabSlideOffset) > 0.2f);
    if (hasTransform) {
        dc_->GetTransform(&prevXform);
        dc_->SetTransform(D2D1::Matrix3x2F::Translation(m.tabSlideOffset, 0.0f) * prevXform);
    }

    switch (m.activeTab) {
        case IslandTab::Now: DrawNowTab(m, body); break;
        case IslandTab::Media: DrawMediaTab(m, body); break;
        case IslandTab::System: DrawSystemTab(m, body); break;
        case IslandTab::Shelf: DrawShelfTab(m, body); break;
        case IslandTab::Clipboard: DrawClipboardTab(m, body); break;
        case IslandTab::Timers: DrawTimersTab(m, body); break;
        case IslandTab::Notes: DrawNotesTab(m, body); break;
        case IslandTab::AI: DrawAiTab(m, body); break;
        default: break;
    }

    if (hasTransform) dc_->SetTransform(prevXform);
    if (pushedFade) dc_->PopLayer();

    if (m.statusToastAlpha > 0.02f && !m.statusToast.empty()) {
        float ySlide = (1.0f - std::min(1.0f, m.statusToastAlpha * 1.4f)) * 8.0f;
        D2D1_RECT_F toast{panel.left + 175, panel.bottom - 30 + ySlide, panel.right - 175, panel.bottom - 6 + ySlide};
        FillRoundRect(toast, 12.0f, WithAlpha(pal.bgBot, 0.94f * m.statusToastAlpha));
        StrokeRoundRect(toast, 12.0f, WithAlpha(accent, 0.72f * m.statusToastAlpha), 1.0f);
        DrawTextStr(m.statusToast, fmtCenterBold_, toast, WithAlpha(pal.textPrimary, m.statusToastAlpha));
    }
}

void IslandRenderer::DrawNowTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    static const wchar_t* kDays[] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
    static const wchar_t* kMonths[] = {L"", L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};

    int h12 = st.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t clk[24], dateStr[48];
    swprintf_s(clk, L"%d:%02d %s", h12, st.wMinute, (st.wHour >= 12) ? L"PM" : L"AM");
    swprintf_s(dateStr, L"%s, %d %s %d", kDays[st.wDayOfWeek % 7], st.wDay, kMonths[st.wMonth], st.wYear);

    D2D1_RECT_F leftCol{body.left, body.top, body.left + 256.0f, body.bottom};
    DrawGlassCard(leftCol, 16.0f, pal);
    DrawTextStr(clk, fmtClock_, {leftCol.left + 14, leftCol.top + 6, leftCol.right - 78, leftCol.top + 44}, pal.textPrimary);
    DrawTextStr(dateStr, fmtSmall_, {leftCol.left + 14, leftCol.top + 42, leftCol.right - 14, leftCol.top + 59}, pal.textSecondary);

    // Weather & AQI glance pill
    D2D1_RECT_F wPill{leftCol.left + 12, leftCol.top + 62, leftCol.right - 12, leftCol.top + 84};
    FillRoundRect(wPill, 8.0f, IsHovered(wPill, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    if (m.weather.ready) {
        wchar_t wStr[96];
        if (m.weather.aqi >= 0) {
            swprintf_s(wStr, L"%.0f°C %s  ·  AQI %d%s%s", m.weather.tempC, m.weather.condition.c_str(),
                       m.weather.aqi, m.weather.city.empty() ? L"" : L" · ", m.weather.city.c_str());
        } else {
            swprintf_s(wStr, L"%.0f°C %s%s%s", m.weather.tempC, m.weather.condition.c_str(),
                       m.weather.city.empty() ? L"" : L" · ", m.weather.city.c_str());
        }
        D2D1_COLOR_F wCol = (m.weather.aqi > 100) ? D2D1::ColorF(0.98f, 0.50f, 0.35f, 1.0f)
                          : (m.weather.aqi >= 0 && m.weather.aqi <= 50 ? D2D1::ColorF(0.32f, 0.90f, 0.62f, 1.0f) : pal.textPrimary);
        DrawTextStr(wStr, fmtMicro_, {wPill.left + 8, wPill.top, wPill.right - 8, wPill.bottom}, wCol);
    } else {
        DrawTextStr(m.weather.loading ? L"Loading weather & AQI..." : L"Weather & AQI (click to refresh)",
                    fmtMicro_, wPill, pal.textMuted);
    }
    AddHit(wPill, HitAction::RefreshWeather, 0);

    // Top-right of clock card: Global Mic Mute pill
    D2D1_RECT_F micPill{leftCol.right - 74, leftCol.top + 12, leftCol.right - 12, leftCol.top + 38};
    D2D1_COLOR_F micCol = m.media.micMuted ? D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f) : D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f);
    FillRoundRect(micPill, 13.0f, WithAlpha(micCol, IsHovered(micPill, m.mousePos) ? 0.28f : 0.16f));
    StrokeRoundRect(micPill, 13.0f, WithAlpha(micCol, 0.50f), 0.9f);
    DrawIconMic({micPill.left + 6, micPill.top + 5, micPill.left + 22, micPill.bottom - 5}, m.media.micMuted, micCol);
    DrawTextStr(m.media.micMuted ? L"Muted" : L"Mic", fmtMicro_, {micPill.left + 21, micPill.top, micPill.right - 4, micPill.bottom}, pal.textPrimary);
    AddHit(micPill, HitAction::MicToggle, 0);

    D2D1_RECT_F aiCard{leftCol.left + 12, leftCol.top + 90, leftCol.right - 12, leftCol.top + 136};
    FillRoundRect(aiCard, 11.0f, WithAlpha(accent, pal.isLight ? 0.12f : 0.14f));
    StrokeRoundRect(aiCard, 11.0f, WithAlpha(accent, 0.28f), 1.0f);
    wchar_t aiLine1[96], aiLine2[96];
    swprintf_s(aiLine1, L"Antigravity: %s%s",
               m.stats.ai.antigravityRunning ? L"Active" : L"Idle",
               m.stats.ai.cliPresent ? L" + CLI" : L"");
    swprintf_s(aiLine2, L"%d total chats (%d in 24h)", m.stats.ai.sessionCount, m.stats.ai.recent24hSessions);
    D2D1_COLOR_F statusDotCol = m.stats.ai.antigravityRunning ? D2D1::ColorF(0.28f, 0.88f, 0.58f, 1.0f) : accent;
    brush_->SetColor(statusDotCol);
    dc_->FillEllipse(D2D1::Ellipse({aiCard.left + 14, aiCard.top + 14}, 3.5f, 3.5f), brush_.Get());
    DrawTextStr(aiLine1, fmtSmall_, {aiCard.left + 23, aiCard.top + 4, aiCard.right - 10, aiCard.top + 24}, accent);
    DrawTextStr(aiLine2, fmtSmall_, {aiCard.left + 12, aiCard.top + 23, aiCard.right - 10, aiCard.top + 43}, pal.textSecondary);

    // 4 Quick shortcut pills: Files, Settings, Snip, Mirror
    static const wchar_t* kQuick[] = {L"Files", L"Settings", L"Snip", L"Mirror"};
    float qw = (leftCol.right - leftCol.left - 24.0f - 18.0f) / 4.0f;
    for (int i = 0; i < 4; i++) {
        D2D1_RECT_F qr{leftCol.left + 12 + i * (qw + 6.0f), leftCol.bottom - 44.0f,
                       leftCol.left + 12 + i * (qw + 6.0f) + qw, leftCol.bottom - 12.0f};
        bool hov = IsHovered(qr, m.mousePos);
        bool activeMirror = (i == 3 && m.mirrorActive);
        FillRoundRect(qr, 10.0f, activeMirror ? WithAlpha(accent, 0.28f) : (hov ? pal.pillBtnHover : pal.pillBtnBg));
        StrokeRoundRect(qr, 10.0f, activeMirror ? WithAlpha(accent, 0.6f) : pal.cardBorder, 0.8f);
        DrawTextStr(kQuick[i], fmtCenter_, qr, pal.textPrimary);
        AddHit(qr, (i == 3) ? HitAction::ToggleMirror : HitAction::QuickAction, i);
    }

    D2D1_RECT_F rightCol{leftCol.right + 12.0f, body.top, body.right, body.bottom};
    if (m.mirrorActive) {
        DrawGlassCard(rightCol, 16.0f, pal);
        D2D1_RECT_F camR{rightCol.left + 10, rightCol.top + 10, rightCol.right - 10, rightCol.bottom - 38};
        if (mirrorBmp_) {
            DrawRoundedBitmap(mirrorBmp_.Get(), camR, 12.0f);
            StrokeRoundRect(camR, 12.0f, WithAlpha(accent, 0.45f), 1.0f);
        } else {
            FillRoundRect(camR, 12.0f, pal.trackBg);
            DrawTextStr(L"Starting camera mirror...", fmtCenter_, camR, pal.textSecondary);
        }
        D2D1_RECT_F closeCam{rightCol.left + 70, rightCol.bottom - 32, rightCol.right - 70, rightCol.bottom - 8};
        FillRoundRect(closeCam, 9.0f, IsHovered(closeCam, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
        DrawTextStr(L"Close Mirror", fmtCenter_, closeCam, pal.textPrimary);
        AddHit(closeCam, HitAction::ToggleMirror, 0);
        return;
    }

    float tw = (rightCol.right - rightCol.left - 8.0f) * 0.5f;
    float th = 50.0f;
    wchar_t cVal[32], rVal[32], nVal[32], bVal[32];
    swprintf_s(cVal, L"%.0f%% CPU", m.stats.cpuPercent);
    swprintf_s(rVal, L"%.1f / %.0f GB", m.stats.ramUsedGb, m.stats.ramTotalGb);
    swprintf_s(nVal, L"↓ %s", FmtNet(m.stats.netDownKBps).c_str());
    if (!m.stats.btBatteries.empty())
        swprintf_s(bVal, L"BT %d%%", m.stats.btBatteries[0].percent);
    else if (m.stats.batteryPercent >= 0)
        swprintf_s(bVal, L"%d%% Bat", m.stats.batteryPercent);
    else
        wcscpy_s(bVal, L"AC Power");

    const wchar_t* tileLabels[] = {L"Processor", L"Memory", L"Network", L"Power / BT"};
    const wchar_t* tileVals[] = {cVal, rVal, nVal, bVal};
    const D2D1_COLOR_F tileCols[] = {
        accent,
        D2D1::ColorF(0.45f, 0.68f, 1.00f, 1.0f),
        D2D1::ColorF(0.24f, 0.86f, 0.62f, 1.0f),
        D2D1::ColorF(0.98f, 0.72f, 0.28f, 1.0f)
    };
    for (int i = 0; i < 4; i++) {
        int col = i % 2, row = i / 2;
        D2D1_RECT_F tr{rightCol.left + col * (tw + 8.0f), rightCol.top + row * (th + 8.0f),
                       rightCol.left + col * (tw + 8.0f) + tw, rightCol.top + row * (th + 8.0f) + th};
        DrawGlassCard(tr, 12.0f, pal, IsHovered(tr, m.mousePos));
        FillRoundRect({tr.left + 8, tr.top + 10, tr.left + 11, tr.bottom - 10}, 1.5f, tileCols[i]);
        DrawTextStr(tileLabels[i], fmtSmall_, {tr.left + 18, tr.top + 6, tr.right - 8, tr.top + 22}, pal.textMuted);
        DrawTextStr(tileVals[i], fmtBody_, {tr.left + 18, tr.top + 23, tr.right - 8, tr.bottom - 5}, pal.textPrimary);
        AddHit(tr, HitAction::SelectTab, static_cast<int>(IslandTab::System));
    }

    D2D1_RECT_F botCard{rightCol.left, rightCol.top + 116.0f, rightCol.right, rightCol.bottom};
    DrawGlassCard(botCard, 14.0f, pal);
    if (m.media.hasSession) {
        float textLeft = botCard.left + 14.0f;
        if (albumArt_) {
            D2D1_RECT_F miniArt{botCard.left + 12, botCard.top + 12, botCard.left + 68, botCard.bottom - 12};
            DrawRoundedBitmap(albumArt_.Get(), miniArt, 10.0f);
            StrokeRoundRect(miniArt, 10.0f, pal.cardBorder, 1.0f);
            textLeft = miniArt.right + 12.0f;
        }
        DrawTextStr(m.media.isPlaying ? L"NOW PLAYING" : L"PAUSED", fmtMicro_,
                    {textLeft, botCard.top + 10, botCard.right - 64, botCard.top + 26}, accent);
        DrawTextStr(m.media.title.empty() ? L"Unknown Track" : m.media.title, fmtTitle_,
                    {textLeft, botCard.top + 26, botCard.right - 64, botCard.top + 50}, pal.textPrimary);
        DrawTextStr(m.media.artist, fmtSmall_,
                    {textLeft, botCard.top + 50, botCard.right - 64, botCard.top + 70}, pal.textSecondary);

        D2D1_RECT_F pp{botCard.right - 56, (botCard.top + botCard.bottom) * 0.5f - 20, botCard.right - 14, (botCard.top + botCard.bottom) * 0.5f + 20};
        bool hov = IsHovered(pp, m.mousePos);
        FillRoundRect(pp, 20.0f, WithAlpha(accent, hov ? 0.36f : 0.24f));
        StrokeRoundRect(pp, 20.0f, WithAlpha(accent, 0.55f), 1.0f);
        if (m.media.isPlaying) DrawIconPause(pp, pal.textPrimary);
        else DrawIconPlay(pp, pal.textPrimary);
        AddHit(pp, HitAction::MediaPlayPause, 0);
    } else if (!m.todos.empty()) {
        DrawTextStr(L"TOP TASK", fmtMicro_, {botCard.left + 14, botCard.top + 10, botCard.right - 14, botCard.top + 26}, accent);
        DrawTextStr(m.todos[0].text, fmtBody_, {botCard.left + 14, botCard.top + 30, botCard.right - 14, botCard.bottom - 10}, pal.textPrimary);
        AddHit(botCard, HitAction::SelectTab, static_cast<int>(IslandTab::Notes));
    }
}

void IslandRenderer::DrawMediaTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    if (m.showLyrics) {
        // Lyrics view: compact top header + scrolling synced lyrics + bottom volume/output row
        D2D1_RECT_F hdr{body.left, body.top, body.right, body.top + 40};
        DrawGlassCard(hdr, 12.0f, pal);
        float txLeft = hdr.left + 10.0f;
        if (albumArt_) {
            D2D1_RECT_F smArt{hdr.left + 6, hdr.top + 6, hdr.left + 34, hdr.bottom - 6};
            DrawRoundedBitmap(albumArt_.Get(), smArt, 6.0f);
            txLeft = smArt.right + 10.0f;
        }
        DrawTextStr(m.media.title.empty() ? L"No active track" : m.media.title, fmtBody_,
                    {txLeft, hdr.top + 2, hdr.right - 135, hdr.top + 22}, pal.textPrimary);
        DrawTextStr(m.media.artist, fmtSmall_, {txLeft, hdr.top + 20, hdr.right - 135, hdr.bottom - 2}, pal.textMuted);

        D2D1_RECT_F covBtn{hdr.right - 74, hdr.top + 7, hdr.right - 8, hdr.bottom - 7};
        FillRoundRect(covBtn, 8.0f, WithAlpha(accent, 0.24f));
        DrawTextStr(L"Cover", fmtCenter_, covBtn, pal.textPrimary);
        AddHit(covBtn, HitAction::ToggleLyrics, 0);

        D2D1_RECT_F lyrCard{body.left, hdr.bottom + 8, body.right, body.bottom - 52};
        DrawGlassCard(lyrCard, 14.0f, pal);
        if (!m.media.hasSession || m.media.title.empty()) {
            DrawTextStr(L"Play a song to load synced lyrics", fmtCenter_, lyrCard, pal.textMuted);
        } else if (m.lyricsLoading) {
            DrawTextStr(L"Fetching synced lyrics...", fmtCenter_, lyrCard, pal.textSecondary);
        } else if (m.lyrics.empty()) {
            DrawTextStr(L"No lyrics found for this track", fmtCenter_, lyrCard, pal.textMuted);
        } else {
            int activeIdx = 0;
            for (size_t i = 0; i < m.lyrics.size(); i++) {
                if (m.lyrics[i].timeSec >= 0.0 && m.lyrics[i].timeSec <= m.media.positionSec + 0.25) {
                    activeIdx = static_cast<int>(i);
                }
            }
            int startIdx = std::max(0, activeIdx - 2);
            for (int row = 0; row < 5; row++) {
                int idx = startIdx + row;
                if (idx >= static_cast<int>(m.lyrics.size())) break;
                bool isCur = (idx == activeIdx);
                D2D1_RECT_F lr{lyrCard.left + 16, lyrCard.top + 8.0f + row * 24.0f, lyrCard.right - 16, lyrCard.top + 32.0f + row * 24.0f};
                DrawTextStr(m.lyrics[idx].text, isCur ? fmtCenterBold_ : fmtCenter_, lr,
                            isCur ? accent : (idx < activeIdx ? pal.textMuted : pal.textSecondary));
            }
        }
    } else {
        D2D1_RECT_F artBox{body.left, body.top + 4, body.left + 116, body.top + 120};
        if (albumArt_) {
            FillRoundRect({artBox.left - 2, artBox.top + 2, artBox.right + 2, artBox.bottom + 5}, 18.0f,
                          D2D1::ColorF(0, 0, 0, pal.isLight ? 0.12f : 0.32f));
            DrawRoundedBitmap(albumArt_.Get(), artBox, 16.0f);
            StrokeRoundRect(artBox, 16.0f, WithAlpha(pal.textPrimary, 0.22f), 1.0f);
        } else {
            DrawGlassCard(artBox, 16.0f, pal);
            float acx = (artBox.left + artBox.right) * 0.5f;
            float acy = (artBox.top + artBox.bottom) * 0.5f;
            const float hs[] = {16.0f, 32.0f, 24.0f, 14.0f};
            for (int b = 0; b < 4; b++) {
                float bx = acx - 19.5f + b * 11.0f;
                FillRoundRect({bx, acy - hs[b] * 0.5f, bx + 6.0f, acy + hs[b] * 0.5f}, 3.0f, WithAlpha(accent, 0.85f));
            }
        }

        D2D1_RECT_F meta{artBox.right + 16, body.top + 4, body.right, body.top + 120};
        DrawTextStr(m.media.hasSession ? (m.media.title.empty() ? L"Active Media Session" : m.media.title) : L"No active media playing",
                    fmtTitle_, {meta.left, meta.top + 2, meta.right - 64, meta.top + 28}, pal.textPrimary);
        std::wstring sub = m.media.artist.empty() ? m.media.appId : m.media.artist;
        if (m.media.hasSession && !m.media.isMusic) sub = L"Video / Browser (music theme paused)";
        DrawTextStr(sub, fmtBody_, {meta.left, meta.top + 28, meta.right - 64, meta.top + 48}, pal.textSecondary);

        for (int b = 0; b < 6; b++) {
            float bh = 4.0f + eqBars_[b] * 25.0f;
            float bx = meta.right - 46.0f + b * 7.0f;
            D2D1_COLOR_F barCol = LerpCol(accent, pal.textPrimary, std::clamp(eqBars_[b] * 0.42f, 0.0f, 0.42f));
            FillRoundRect({bx, meta.top + 36 - bh, bx + 4.0f, meta.top + 36}, 2.0f, barCol);
        }

        // Interactive click/drag seekable timeline
        float prog = (m.media.durationSec > 0.1) ? static_cast<float>(std::clamp(m.media.positionSec / m.media.durationSec, 0.0, 1.0)) : 0.0f;
        D2D1_RECT_F tlBg{meta.left, meta.top + 59, meta.right, meta.top + 64};
        FillRoundRect(tlBg, 2.5f, pal.trackBg);
        float tlFill = (tlBg.right - tlBg.left) * prog;
        if (tlFill > 2.0f) {
            FillRoundRect({tlBg.left, tlBg.top, tlBg.left + tlFill, tlBg.bottom}, 2.5f, accent);
            brush_->SetColor(pal.textPrimary);
            dc_->FillEllipse(D2D1::Ellipse({tlBg.left + tlFill, (tlBg.top + tlBg.bottom) * 0.5f}, 4.8f, 4.8f), brush_.Get());
        }
        if (m.media.hasSession && m.media.durationSec > 0.5) {
            AddHit({tlBg.left, tlBg.top - 8, tlBg.right, tlBg.bottom + 8}, HitAction::MediaSeek, 0);
        }
        DrawTextStr(FmtTimeMMSS(m.media.positionSec), fmtSmall_, {meta.left, meta.top + 66, meta.left + 60, meta.top + 82}, pal.textMuted);
        DrawTextStr(FmtTimeMMSS(m.media.durationSec), fmtSmall_, {meta.right - 50, meta.top + 66, meta.right, meta.top + 82}, pal.textMuted);

        D2D1_RECT_F prevR{meta.left, meta.top + 86, meta.left + 52, meta.top + 118};
        D2D1_RECT_F ppR{prevR.right + 8, meta.top + 84, prevR.right + 78, meta.top + 120};
        D2D1_RECT_F nextR{ppR.right + 8, meta.top + 86, ppR.right + 60, meta.top + 118};

        auto drawIconBtn = [&](const D2D1_RECT_F& r, HitAction act, bool pri, int kind) {
            bool hov = IsHovered(r, m.mousePos);
            D2D1_COLOR_F c = pri ? WithAlpha(accent, hov ? 0.42f : 0.28f) : (hov ? pal.pillBtnHover : pal.pillBtnBg);
            FillRoundRect(r, pri ? 18.0f : 12.0f, c);
            StrokeRoundRect(r, pri ? 18.0f : 12.0f, pri ? WithAlpha(accent, 0.58f) : pal.cardBorder, 1.0f);
            if (kind == 0) DrawIconPrev(r, pal.textPrimary);
            else if (kind == 1) { if (m.media.isPlaying) DrawIconPause(r, pal.textPrimary); else DrawIconPlay(r, pal.textPrimary); }
            else DrawIconNext(r, pal.textPrimary);
            AddHit(r, act, 0);
        };
        drawIconBtn(prevR, HitAction::MediaPrev, false, 0);
        drawIconBtn(ppR, HitAction::MediaPlayPause, true, 1);
        drawIconBtn(nextR, HitAction::MediaNext, false, 2);

        D2D1_RECT_F lyrBtn{nextR.right + 12, meta.top + 87, nextR.right + 86, meta.top + 117};
        FillRoundRect(lyrBtn, 11.0f, IsHovered(lyrBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
        StrokeRoundRect(lyrBtn, 11.0f, pal.cardBorder, 0.9f);
        DrawTextStr(L"Lyrics", fmtCenter_, lyrBtn, pal.textPrimary);
        AddHit(lyrBtn, HitAction::ToggleLyrics, 0);

        D2D1_RECT_F outBtn{lyrBtn.right + 8, meta.top + 87, meta.right, meta.top + 117};
        FillRoundRect(outBtn, 11.0f, IsHovered(outBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
        StrokeRoundRect(outBtn, 11.0f, pal.cardBorder, 0.9f);
        std::wstring outLbl = m.media.activeOutputName.empty() ? L"Audio Out" : m.media.activeOutputName;
        DrawTextStr(outLbl, fmtCenter_, outBtn, pal.textSecondary);
        AddHit(outBtn, HitAction::CycleOutput, 0);
    }

    // Bottom Volume + Mic bar
    D2D1_RECT_F volCard{body.left, body.bottom - 46, body.right, body.bottom};
    DrawGlassCard(volCard, 13.0f, pal);

    D2D1_RECT_F muteBtn{volCard.left + 8, volCard.top + 7, volCard.left + 44, volCard.bottom - 7};
    FillRoundRect(muteBtn, 9.0f, IsHovered(muteBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(muteBtn, 9.0f, pal.cardBorder, 0.8f);
    DrawIconSpeaker(muteBtn, m.media.masterMuted, m.media.masterMuted ? D2D1::ColorF(0.98f, 0.38f, 0.42f, 1.0f) : pal.textPrimary);
    AddHit(muteBtn, HitAction::MediaMute, 0);

    D2D1_RECT_F slider{muteBtn.right + 12, volCard.top + 20, volCard.right - 118, volCard.top + 26};
    FillRoundRect(slider, 3.0f, pal.trackBg);
    float fillW = (slider.right - slider.left) * std::clamp(m.volumeVisual, 0.0f, 1.0f);
    if (fillW > 2.0f) {
        FillRoundRect({slider.left, slider.top, slider.left + fillW, slider.bottom}, 3.0f, accent);
        brush_->SetColor(pal.textPrimary);
        dc_->FillEllipse(D2D1::Ellipse({slider.left + fillW, (slider.top + slider.bottom) * 0.5f}, 5.2f, 5.2f), brush_.Get());
    }
    AddHit({slider.left, volCard.top + 6, slider.right, volCard.bottom - 6}, HitAction::VolumeBar, 0);

    wchar_t vPct[16];
    swprintf_s(vPct, L"%d%%", static_cast<int>(std::round(m.media.masterVolume * 100.0f)));
    DrawTextStr(vPct, fmtCenterBold_, {slider.right + 6, volCard.top, slider.right + 50, volCard.bottom}, pal.textPrimary);

    D2D1_RECT_F micBtn{volCard.right - 64, volCard.top + 7, volCard.right - 8, volCard.bottom - 7};
    D2D1_COLOR_F mc = m.media.micMuted ? D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f) : D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f);
    FillRoundRect(micBtn, 9.0f, WithAlpha(mc, IsHovered(micBtn, m.mousePos) ? 0.26f : 0.14f));
    StrokeRoundRect(micBtn, 9.0f, WithAlpha(mc, 0.45f), 0.8f);
    DrawIconMic({micBtn.left + 4, micBtn.top + 4, micBtn.left + 20, micBtn.bottom - 4}, m.media.micMuted, mc);
    DrawTextStr(m.media.micMuted ? L"Off" : L"Mic", fmtMicro_, {micBtn.left + 19, micBtn.top, micBtn.right - 4, micBtn.bottom}, pal.textPrimary);
    AddHit(micBtn, HitAction::MicToggle, 0);
}

void IslandRenderer::DrawSystemTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    // Top bar: Telemetry | Dev Ports (N)  +  Live Ping chip
    D2D1_RECT_F topBar{body.left, body.top, body.right, body.top + 28};
    D2D1_RECT_F tBtn{topBar.left, topBar.top, topBar.left + 106, topBar.bottom};
    D2D1_RECT_F pBtn{tBtn.right + 8, topBar.top, tBtn.right + 132, topBar.bottom};
    FillRoundRect(tBtn, 9.0f, m.systemSubTab == 0 ? WithAlpha(accent, 0.24f) : pal.pillBtnBg);
    StrokeRoundRect(tBtn, 9.0f, m.systemSubTab == 0 ? WithAlpha(accent, 0.55f) : pal.cardBorder, 0.9f);
    DrawTextStr(L"Telemetry", fmtCenter_, tBtn, pal.textPrimary);
    AddHit(tBtn, HitAction::SystemSubTab, 0);

    wchar_t portTabLbl[32];
    swprintf_s(portTabLbl, L"Dev Ports (%zu)", m.stats.devPorts.size());
    FillRoundRect(pBtn, 9.0f, m.systemSubTab == 1 ? WithAlpha(accent, 0.24f) : pal.pillBtnBg);
    StrokeRoundRect(pBtn, 9.0f, m.systemSubTab == 1 ? WithAlpha(accent, 0.55f) : pal.cardBorder, 0.9f);
    DrawTextStr(portTabLbl, fmtCenter_, pBtn, pal.textPrimary);
    AddHit(pBtn, HitAction::SystemSubTab, 1);

    D2D1_RECT_F pingBtn{topBar.right - 128, topBar.top, topBar.right, topBar.bottom};
    FillRoundRect(pingBtn, 9.0f, IsHovered(pingBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(pingBtn, 9.0f, pal.cardBorder, 0.9f);
    wchar_t pingLbl[32];
    if (m.stats.pingMs >= 0) swprintf_s(pingLbl, L"Ping: %d ms", m.stats.pingMs);
    else wcscpy_s(pingLbl, L"Ping: Offline");
    D2D1_COLOR_F pingCol = (m.stats.pingMs >= 0 && m.stats.pingMs < 60) ? D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f)
                         : (m.stats.pingMs >= 60 ? D2D1::ColorF(0.98f, 0.72f, 0.28f, 1.0f) : pal.textMuted);
    DrawTextStr(pingLbl, fmtCenterBold_, pingBtn, pingCol);
    AddHit(pingBtn, HitAction::SystemPingNow, 0);

    D2D1_RECT_F area{body.left, topBar.bottom + 8.0f, body.right, body.bottom};

    if (m.systemSubTab == 1) {
        if (m.stats.devPorts.empty()) {
            DrawGlassCard(area, 14.0f, pal);
            DrawTextStr(L"No active localhost dev servers listening right now", fmtCenter_, area, pal.textMuted);
            return;
        }
        size_t maxRows = std::min<size_t>(m.stats.devPorts.size(), 4);
        for (size_t i = 0; i < maxRows; i++) {
            const auto& dp = m.stats.devPorts[i];
            float y = area.top + static_cast<float>(i) * 40.0f;
            D2D1_RECT_F row{area.left, y, area.right, y + 34.0f};
            DrawGlassCard(row, 10.0f, pal, IsHovered(row, m.mousePos));

            wchar_t pStr[24];
            swprintf_s(pStr, L":%u", dp.port);
            DrawTextStr(pStr, fmtCenterBold_, {row.left + 8, row.top, row.left + 72, row.bottom}, accent);
            DrawTextStr(dp.processName, fmtBody_, {row.left + 78, row.top, row.right - 146, row.bottom}, pal.textPrimary);

            D2D1_RECT_F openR{row.right - 138, row.top + 5, row.right - 66, row.bottom - 5};
            FillRoundRect(openR, 7.0f, WithAlpha(accent, 0.24f));
            DrawTextStr(L"Browser", fmtCenter_, openR, pal.textPrimary);
            AddHit(openR, HitAction::DevPortOpen, static_cast<int>(dp.port));

            D2D1_RECT_F killR{row.right - 60, row.top + 5, row.right - 8, row.bottom - 5};
            FillRoundRect(killR, 7.0f, WithAlpha(D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f), 0.22f));
            DrawTextStr(L"Kill", fmtCenter_, killR, pal.textPrimary);
            AddHit(killR, HitAction::DevPortKill, static_cast<int>(dp.pid));
        }
        return;
    }

    float halfW = (area.right - area.left - 12.0f) * 0.5f;
    D2D1_RECT_F cpuCard{area.left, area.top, area.left + halfW, area.top + 82};
    DrawGlassCard(cpuCard, 14.0f, pal);
    wchar_t cpuLbl[48];
    swprintf_s(cpuLbl, L"CPU  %.1f%%", m.stats.cpuPercent);
    DrawTextStr(cpuLbl, fmtSmall_, {cpuCard.left + 12, cpuCard.top + 4, cpuCard.right - 12, cpuCard.top + 22}, pal.textPrimary);
    DrawSparkline({cpuCard.left + 10, cpuCard.top + 24, cpuCard.right - 10, cpuCard.bottom - 6}, m.stats.cpuHistory, accent, pal);

    D2D1_RECT_F netCard{cpuCard.right + 12, area.top, area.right, area.top + 82};
    DrawGlassCard(netCard, 14.0f, pal);
    wchar_t netLbl[64];
    swprintf_s(netLbl, L"↓ %s   ↑ %s", FmtNet(m.stats.netDownKBps).c_str(), FmtNet(m.stats.netUpKBps).c_str());
    DrawTextStr(netLbl, fmtSmall_, {netCard.left + 12, netCard.top + 4, netCard.right - 12, netCard.top + 22}, pal.textPrimary);
    DrawSparkline({netCard.left + 10, netCard.top + 24, netCard.right - 10, netCard.bottom - 6},
                  m.stats.netHistory, D2D1::ColorF(0.24f, 0.86f, 0.62f, 1.0f), pal);

    D2D1_RECT_F ramCard{area.left, cpuCard.bottom + 8, area.left + 178, area.bottom};
    DrawGlassCard(ramCard, 14.0f, pal);
    DrawRing({ramCard.left + 40, (ramCard.top + ramCard.bottom) * 0.5f}, 21.0f, 4.8f, m.stats.ramPercent / 100.0f,
             accent, pal.trackBg);
    wchar_t ramPct[16], ramGb[32];
    swprintf_s(ramPct, L"%.0f%%", m.stats.ramPercent);
    swprintf_s(ramGb, L"%.1f / %.0f GB", m.stats.ramUsedGb, m.stats.ramTotalGb);
    DrawTextStr(ramPct, fmtCenterBold_, {ramCard.left + 16, ramCard.top, ramCard.left + 64, ramCard.bottom}, pal.textPrimary);
    DrawTextStr(L"Memory", fmtSmall_, {ramCard.left + 74, ramCard.top + 16, ramCard.right - 8, ramCard.top + 36}, pal.textMuted);
    DrawTextStr(ramGb, fmtBody_, {ramCard.left + 74, ramCard.top + 36, ramCard.right - 8, ramCard.top + 58}, pal.textPrimary);

    D2D1_RECT_F btCard{ramCard.right + 10, cpuCard.bottom + 8, area.right, area.bottom};
    DrawGlassCard(btCard, 14.0f, pal);
    wchar_t powStr[64];
    if (m.stats.batteryPercent >= 0) {
        swprintf_s(powStr, L"Laptop Battery: %d%% %s", m.stats.batteryPercent,
                   m.stats.batteryCharging ? L"(Charging)" : (m.stats.onAcPower ? L"(AC)" : L"(On Battery)"));
    } else {
        wcscpy_s(powStr, L"Power: AC Connected");
    }
    DrawTextStr(powStr, fmtBody_, {btCard.left + 14, btCard.top + 8, btCard.right - 12, btCard.top + 30}, pal.textPrimary);

    if (m.stats.btBatteries.empty()) {
        DrawTextStr(L"Bluetooth Battery: No connected headsets/devices reporting level", fmtSmall_,
                    {btCard.left + 14, btCard.top + 34, btCard.right - 12, btCard.top + 58}, pal.textMuted);
    } else {
        for (size_t i = 0; i < std::min<size_t>(m.stats.btBatteries.size(), 2); i++) {
            wchar_t btxt[128];
            swprintf_s(btxt, L"BT: %s — %d%%", m.stats.btBatteries[i].name.c_str(), m.stats.btBatteries[i].percent);
            DrawTextStr(btxt, fmtSmall_, {btCard.left + 14, btCard.top + 32.0f + i * 22.0f, btCard.right - 12, btCard.top + 54.0f + i * 22.0f},
                        D2D1::ColorF(0.24f, 0.86f, 0.62f, 1.0f));
        }
    }
}

void IslandRenderer::DrawShelfTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    D2D1_RECT_F hdr{body.left, body.top, body.right, body.top + 36};
    FillRoundRect(hdr, 12.0f, WithAlpha(accent, m.dragHover > 0.1f ? 0.25f : 0.11f));
    StrokeRoundRect(hdr, 12.0f, WithAlpha(accent, 0.45f), 1.0f);
    DrawTextStr(L"Drop in or drag rows out", fmtSmall_, {hdr.left + 12, hdr.top, hdr.right - 310, hdr.bottom}, pal.textPrimary);

    // File type filter buttons: All / Images / Files
    static const wchar_t* kFileLabels[3] = {L"All", L"IMG", L"FILE"};
    float fBtnW = 44.0f;
    float filterRight = hdr.right - 10.0f;
    for (int i = 2; i >= 0; i--) {
        D2D1_RECT_F fBtn{filterRight - fBtnW, hdr.top + 5, filterRight, hdr.bottom - 5};
        bool fh = IsHovered(fBtn, m.mousePos);
        bool fSel = m.settings.shelfFilterType == i;
        FillRoundRect(fBtn, 7.0f, fSel ? WithAlpha(accent, 0.45f) : (fh ? pal.pillBtnHover : pal.pillBtnBg));
        StrokeRoundRect(fBtn, 7.0f, pal.cardBorder, 0.8f);
        DrawTextStr(kFileLabels[i], fmtMicro_, fBtn, pal.textPrimary);
        AddHit(fBtn, HitAction::ShelfFilterType, i);
        filterRight -= fBtnW + 6.0f;
    }

    float actionRight = filterRight - 10.0f;
    auto addActionBtn = [&](const wchar_t* label, HitAction act, float width, bool secondary = false) {
        D2D1_RECT_F btn{actionRight - width, hdr.top + 5, actionRight, hdr.bottom - 5};
        bool hov = IsHovered(btn, m.mousePos);
        FillRoundRect(btn, 8.0f, hov ? pal.pillBtnHover : pal.pillBtnBg);
        StrokeRoundRect(btn, 8.0f, pal.cardBorder, 0.8f);
        DrawTextStr(label, fmtMicro_, btn, secondary ? pal.textSecondary : pal.textPrimary);
        AddHit(btn, act, 0);
        actionRight -= width + 6.0f;
    };

    addActionBtn(L"Clear", HitAction::ShelfClear, 44.0f, true);
    addActionBtn(L"To PDF", HitAction::ShelfExportPdf, 44.0f);
    addActionBtn(L"Paste Img", HitAction::ShelfPasteImg, 60.0f);
    addActionBtn(m.phoneShareActive ? L"Stop QR" : L"Phone Drop", HitAction::ShelfTogglePhone, 70.0f);

    D2D1_RECT_F listArea{body.left, hdr.bottom + 8.0f, body.right, body.bottom};
    if (m.phoneShareActive) {
        D2D1_RECT_F qrCard{body.left, hdr.bottom + 8.0f, body.left + 162.0f, body.bottom};
        DrawGlassCard(qrCard, 12.0f, pal);
        D2D1_RECT_F qrBox{qrCard.left + 16, qrCard.top + 8, qrCard.right - 16, qrCard.top + 138};
        DrawQrCode(qrBox, m.qrModules, m.qrSize);
        DrawTextStr(m.phoneShareUrl, fmtMicro_, {qrCard.left + 6, qrBox.bottom + 4, qrCard.right - 6, qrCard.bottom - 4}, accent);
        listArea.left = qrCard.right + 10.0f;
    }

    std::vector<size_t> visibleIdx;
    visibleIdx.reserve(4);
    for (size_t i = 0; i < m.shelf.size(); i++) {
        int ft = m.settings.shelfFilterType;
        if (ft == 1 && !m.shelf[i].isImage) continue;
        if (ft == 2 && m.shelf[i].isImage) continue;
        visibleIdx.push_back(i);
        if (visibleIdx.size() >= 4) break;
    }

    if (visibleIdx.empty()) {
        DrawTextStr(m.shelf.empty()
                        ? (m.phoneShareActive ? L"Scan QR on phone Wi-Fi to send files or text"
                                              : L"Shelf is empty — drop files or screenshots here")
                        : (m.settings.shelfFilterType == 1 ? L"No images in Shelf" : L"No files in Shelf"),
                    fmtCenter_, listArea, pal.textMuted);
        return;
    }

    for (size_t rowIdx = 0; rowIdx < visibleIdx.size(); rowIdx++) {
        size_t i = visibleIdx[rowIdx];
        float y = listArea.top + static_cast<float>(rowIdx) * 38.0f;
        D2D1_RECT_F row{listArea.left, y, listArea.right, y + 32.0f};
        DrawGlassCard(row, 10.0f, pal, IsHovered(row, m.mousePos));
        bool isImg = m.shelf[i].isImage;
        float btnSpan = isImg ? 218.0f : 182.0f;
        AddHit({row.left, row.top, row.right - btnSpan, row.bottom}, HitAction::ShelfStartDrag, static_cast<int>(i));

        D2D1_RECT_F thumbR{row.left + 6, row.top + 4, row.left + 30, row.bottom - 4};
        if (ID2D1Bitmap* thumb = GetShelfThumbBitmap(m.shelf[i].path)) {
            DrawRoundedBitmap(thumb, thumbR, 5.0f);
        } else {
            DrawTextStr(isImg ? L"IMG" : L"FILE", fmtMicro_, thumbR, accent);
        }
        DrawTextStr(m.shelf[i].name, fmtBody_, {row.left + 36, row.top, row.right - btnSpan - 4, row.bottom}, pal.textPrimary);

        if (isImg) {
            D2D1_RECT_F ocrR{row.right - 216, row.top + 4, row.right - 178, row.bottom - 4};
            FillRoundRect(ocrR, 7.0f, WithAlpha(accent, 0.20f));
            DrawTextStr(L"OCR", fmtMicro_, ocrR, pal.textPrimary);
            AddHit(ocrR, HitAction::ShelfOcr, static_cast<int>(i));

            bool isPng = (m.shelf[i].name.size() >= 4 && _wcsicmp(m.shelf[i].name.c_str() + m.shelf[i].name.size() - 4, L".png") == 0);
            D2D1_RECT_F convR{row.right - 174, row.top + 4, row.right - 129, row.bottom - 4};
            FillRoundRect(convR, 7.0f, pal.pillBtnBg);
            DrawTextStr(isPng ? L"→JPG" : L"→PNG", fmtMicro_, convR, pal.textSecondary);
            AddHit(convR, HitAction::ShelfConvert, static_cast<int>(i));
        } else {
            D2D1_RECT_F ingR{row.right - 178, row.top + 4, row.right - 130, row.bottom - 4};
            FillRoundRect(ingR, 7.0f, WithAlpha(accent, 0.20f));
            DrawTextStr(L"Vault+", fmtMicro_, ingR, pal.textPrimary);
            AddHit(ingR, HitAction::ShelfIngestVault, static_cast<int>(i));
        }

        D2D1_RECT_F openR{row.right - 126, row.top + 4, row.right - 76, row.bottom - 4};
        D2D1_RECT_F copyR{row.right - 72, row.top + 4, row.right - 28, row.bottom - 4};
        D2D1_RECT_F delR{row.right - 24, row.top + 4, row.right - 4, row.bottom - 4};
        FillRoundRect(openR, 7.0f, WithAlpha(accent, 0.24f));
        DrawTextStr(L"Open", fmtMicro_, openR, pal.textPrimary);
        AddHit(openR, HitAction::ShelfOpen, static_cast<int>(i));

        FillRoundRect(copyR, 7.0f, pal.pillBtnBg);
        DrawTextStr(isImg ? L"Copy" : L"Path", fmtMicro_, copyR, pal.textSecondary);
        AddHit(copyR, HitAction::ShelfCopyPath, static_cast<int>(i));

        FillRoundRect(delR, 7.0f, pal.pillBtnBg);
        DrawTextStr(L"×", fmtCenterBold_, delR, pal.textMuted);
        AddHit(delR, HitAction::ShelfRemove, static_cast<int>(i));
    }
}

void IslandRenderer::DrawClipboardTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    D2D1_RECT_F hdr{body.left, body.top, body.right, body.top + 28};
    DrawTextStr(L"Recent Clipboard History (click Copy or Translate)", fmtSmall_, {hdr.left + 4, hdr.top, hdr.right - 70, hdr.bottom}, pal.textSecondary);
    D2D1_RECT_F clr{hdr.right - 64, hdr.top + 2, hdr.right, hdr.bottom - 2};
    FillRoundRect(clr, 8.0f, IsHovered(clr, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(clr, 8.0f, pal.cardBorder, 0.8f);
    DrawTextStr(L"Clear", fmtCenter_, clr, pal.textSecondary);
    AddHit(clr, HitAction::ClipClear, 0);

    if (m.clips.empty()) {
        DrawTextStr(L"Copy text anywhere in Windows and it will appear here", fmtCenter_, {body.left, hdr.bottom, body.right, body.bottom}, pal.textMuted);
        return;
    }

    size_t maxItems = std::min<size_t>(m.clips.size(), 4);
    for (size_t i = 0; i < maxItems; i++) {
        float y = hdr.bottom + 6.0f + static_cast<float>(i) * 40.0f;
        D2D1_RECT_F row{body.left, y, body.right, y + 34.0f};
        DrawGlassCard(row, 10.0f, pal, IsHovered(row, m.mousePos));
        DrawTextStr(m.clips[i].timestamp, fmtMicro_, {row.left + 8, row.top, row.left + 64, row.bottom}, accent);
        DrawTextStr(m.clips[i].preview, fmtBody_, {row.left + 66, row.top, row.right - 134, row.bottom}, pal.textPrimary);

        D2D1_RECT_F copyBtn{row.right - 126, row.top + 5, row.right - 70, row.bottom - 5};
        FillRoundRect(copyBtn, 7.0f, WithAlpha(accent, 0.24f));
        DrawTextStr(L"Copy", fmtCenter_, copyBtn, pal.textPrimary);
        AddHit(copyBtn, HitAction::ClipCopy, static_cast<int>(i));

        D2D1_RECT_F trBtn{row.right - 66, row.top + 5, row.right - 6, row.bottom - 5};
        FillRoundRect(trBtn, 7.0f, pal.pillBtnBg);
        DrawTextStr(m.clips[i].isUrl ? L"Open" : L"Translate", fmtCenter_, trBtn, pal.textSecondary);
        AddHit(trBtn, HitAction::ClipTranslate, static_cast<int>(i));
    }
}

void IslandRenderer::DrawTimersTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;

    // Left panel: timer status and presets
    D2D1_RECT_F leftPanel{body.left, body.top, body.left + 260.0f, body.bottom};
    DrawGlassCard(leftPanel, 12.0f, pal);
    D2D1_POINT_2F c{(leftPanel.left + leftPanel.right) * 0.5f, (leftPanel.top + leftPanel.bottom) * 0.5f};

    DrawTextStr(m.timer.stopwatch ? L"Stopwatch" : (m.timer.finished ? L"Time's up!" : (m.timer.running ? L"Running" : L"Ready")),
                fmtCenter_, {leftPanel.left + 20, c.y - 12, leftPanel.right - 20, c.y + 10}, pal.textSecondary);

    if (m.timer.stopwatch) {
        std::wstring tStr = FmtTimeMMSS(m.timer.elapsedSec);
        DrawTextStr(tStr, fmtCenterBold_, {leftPanel.left + 20, c.y + 12, leftPanel.right - 20, c.y + 44}, accent);
    } else {
        std::wstring tStr = FmtTimeMMSS(m.timer.remainingSec);
        DrawTextStr(tStr, fmtCenterBold_, {leftPanel.left + 20, c.y + 12, leftPanel.right - 20, c.y + 44}, accent);
        float pct = (m.timer.totalSec > 0.1) ? static_cast<float>(m.timer.remainingSec / m.timer.totalSec) : 0.0f;
        DrawRing({c.x, c.y + 62}, 24.0f, 3.0f, pct, accent, pal.trackBg);
    }

    D2D1_RECT_F ttRight{leftPanel.left, leftPanel.top + 160, leftPanel.right, body.bottom};
    static const wchar_t* kTmrLbl[] = {L"Pomodoro", L"5 min", L"10 min"};
    static const int kTmrVal[] = {1500, 300, 600};
    float tw = (ttRight.right - ttRight.left - 18.0f) / 3.0f;
    for (int i = 0; i < 3; i++) {
        D2D1_RECT_F tpR{ttRight.left + i * (tw + 6.0f), ttRight.top + 8, ttRight.left + i * (tw + 6.0f) + tw, ttRight.top + 32};
        FillRoundRect(tpR, 7.0f, IsHovered(tpR, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
        StrokeRoundRect(tpR, 7.0f, pal.cardBorder, 0.8f);
        DrawTextStr(kTmrLbl[i], fmtCenter_, tpR, pal.textSecondary);
        AddHit(tpR, HitAction::TimerPreset, kTmrVal[i]);
    }

    // Right panel: controls
    D2D1_RECT_F rightPanel{leftPanel.right + 16.0f, body.top, body.right, body.bottom};
    DrawGlassCard(rightPanel, 12.0f, pal);

    D2D1_RECT_F minusR{rightPanel.left + 20, rightPanel.top + 60, rightPanel.left + 94, rightPanel.top + 98};
    D2D1_RECT_F plusR{minusR.right + 10, minusR.top, minusR.right + 94, minusR.bottom};
    FillRoundRect(minusR, 10.0f, IsHovered(minusR, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    FillRoundRect(plusR, 10.0f, IsHovered(plusR, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(minusR, 10.0f, pal.cardBorder, 0.8f);
    StrokeRoundRect(plusR, 10.0f, pal.cardBorder, 0.8f);
    DrawTextStr(L"-1 min", fmtCenter_, minusR, pal.textPrimary);
    DrawTextStr(L"+1 min", fmtCenter_, plusR, pal.textPrimary);
    AddHit(minusR, HitAction::TimerAdjust, -60);
    AddHit(plusR, HitAction::TimerAdjust, 60);

    D2D1_RECT_F spBtn{rightPanel.left + 20, rightPanel.bottom - 50, rightPanel.left + 180, rightPanel.bottom - 10};
    D2D1_RECT_F rstBtn{spBtn.right + 14, rightPanel.bottom - 50, rightPanel.right - 20, rightPanel.bottom - 10};
    FillRoundRect(spBtn, 14.0f, WithAlpha(accent, IsHovered(spBtn, m.mousePos) ? 0.38f : 0.28f));
    StrokeRoundRect(spBtn, 14.0f, WithAlpha(accent, 0.55f), 1.0f);
    DrawTextStr(m.timer.running ? L"Pause" : L"Start", fmtCenterBold_, spBtn, pal.textPrimary);
    AddHit(spBtn, HitAction::TimerStartPause, 0);

    FillRoundRect(rstBtn, 14.0f, IsHovered(rstBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    StrokeRoundRect(rstBtn, 14.0f, pal.cardBorder, 0.8f);
    DrawTextStr(L"Reset", fmtCenter_, rstBtn, pal.textSecondary);
    AddHit(rstBtn, HitAction::TimerReset, 0);
}

void IslandRenderer::DrawNotesTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    float leftW = 316.0f;
    bool blink = (static_cast<int>(m.animTimeSec * 2.0) % 2) == 0;

    // Left: To-Do List + inline type + clipboard add
    D2D1_RECT_F left{body.left, body.top, body.left + leftW, body.bottom - 50};
    DrawGlassCard(left, 14.0f, pal);
    DrawTextStr(L"To-Dos", fmtBody_, {left.left + 12, left.top + 6, left.left + 84, left.top + 28}, accent);

    D2D1_RECT_F typeBtn{left.right - 186, left.top + 6, left.right - 108, left.top + 28};
    FillRoundRect(typeBtn, 8.0f, m.editMode == 1 ? WithAlpha(accent, 0.34f) : (IsHovered(typeBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg));
    DrawTextStr(m.editMode == 1 ? L"Typing..." : L"+ Type", fmtCenter_, typeBtn, pal.textPrimary);
    AddHit(typeBtn, HitAction::EditTodoStart, 0);

    D2D1_RECT_F addBtn{left.right - 102, left.top + 6, left.right - 8, left.top + 28};
    FillRoundRect(addBtn, 8.0f, WithAlpha(accent, IsHovered(addBtn, m.mousePos) ? 0.32f : 0.22f));
    DrawTextStr(L"+ Clipboard", fmtCenter_, addBtn, pal.textPrimary);
    AddHit(addBtn, HitAction::AddTodoFromClip, 0);

    float listTop = left.top + 34.0f;
    size_t maxTodos = 4;
    if (m.editMode == 1) {
        D2D1_RECT_F inp{left.left + 10, listTop, left.right - 10, listTop + 26};
        FillRoundRect(inp, 7.0f, pal.tabTrackBg);
        StrokeRoundRect(inp, 7.0f, accent, 1.1f);
        std::wstring disp = m.editBuffer.empty() ? (blink ? L"Type task & press Enter|" : L"Type task & press Enter")
                                                 : (m.editBuffer + (blink ? L"|" : L""));
        DrawTextStr(disp, fmtSmall_, {inp.left + 8, inp.top, inp.right - 8, inp.bottom}, m.editBuffer.empty() ? pal.textMuted : pal.textPrimary);
        listTop += 30.0f;
        maxTodos = 3;
    }

    for (size_t i = 0; i < std::min<size_t>(m.todos.size(), maxTodos); i++) {
        float y = listTop + static_cast<float>(i) * 29.0f;
        D2D1_RECT_F chk{left.left + 10, y + 4, left.left + 28, y + 22};
        FillRoundRect(chk, 5.5f, m.todos[i].done ? accent : pal.pillBtnBg);
        StrokeRoundRect(chk, 5.5f, m.todos[i].done ? accent : pal.cardBorder, 0.9f);
        if (m.todos[i].done) DrawTextStr(L"✓", fmtCenterBold_, chk, pal.isLight ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0, 0, 0, 1));
        AddHit(chk, HitAction::ToggleTodo, static_cast<int>(i));

        DrawTextStr(m.todos[i].text, fmtSmall_, {left.left + 34, y, left.right - 30, y + 26},
                    m.todos[i].done ? pal.textMuted : pal.textPrimary);

        D2D1_RECT_F del{left.right - 26, y + 3, left.right - 8, y + 23};
        DrawTextStr(L"×", fmtCenter_, del, pal.textMuted);
        AddHit(del, HitAction::DeleteTodo, static_cast<int>(i));
    }

    // Right: Editable Scratchpad
    D2D1_RECT_F right{left.right + 10, body.top, body.right, body.bottom - 50};
    DrawGlassCard(right, 14.0f, pal);
    if (m.editMode == 2) StrokeRoundRect(right, 14.0f, accent, 1.2f);
    DrawTextStr(L"Scratchpad", fmtBody_, {right.left + 12, right.top + 6, right.left + 110, right.top + 28}, accent);
    D2D1_RECT_F pBtn{right.right - 108, right.top + 6, right.right - 8, right.top + 28};
    FillRoundRect(pBtn, 8.0f, IsHovered(pBtn, m.mousePos) ? pal.pillBtnHover : pal.pillBtnBg);
    DrawTextStr(L"Paste Note", fmtCenter_, pBtn, pal.textPrimary);
    AddHit(pBtn, HitAction::PasteNoteFromClip, 0);

    D2D1_RECT_F noteBox{right.left + 10, right.top + 32, right.right - 10, right.bottom - 8};
    std::wstring noteTxt = (m.editMode == 2) ? (m.editBuffer + (blink ? L"|" : L"")) : m.quickNote;
    DrawTextStr(noteTxt.empty() ? L"Click here to type a note..." : noteTxt, fmtSmall_, noteBox,
                (m.editMode == 2) ? pal.textPrimary : pal.textSecondary);
    AddHit(noteBox, HitAction::EditNoteStart, 0);

    // Bottom Settings strip with hover hint — 2 compact rows fitting all controls
    const wchar_t* hoverHint = nullptr;
    float gap = 3.0f;
    float btnW = 54.0f;
    float btnH = 20.0f;
    float rowH = 22.0f;
    int rows = 2;
    D2D1_RECT_F bar{body.left, body.bottom - 45.0f, body.right, body.bottom};
    int maxPerRow = std::max(1, static_cast<int>((bar.right - bar.left + gap) / (btnW + gap)));

    struct SetDef {
        const wchar_t* lbl;
        bool on;
        HitAction act;
        const wchar_t* hint;
    };
    static const wchar_t* kThemes[] = {L"Liquid", L"Black", L"Candy", L"Light", L"Graphite", L"Cyber", L"Miniml", L"Pastel", L"Neon", L"Mono", L"Nature"};
    static const wchar_t* kFsModes[] = {L"FS: Hide", L"FS: Strip", L"FS: On"};
    static const wchar_t* kPosModes[] = {L"Browser", L"Center", L"Right", L"T-Left", L"B-Left", L"B-Cntr", L"B-Rght"};
    const wchar_t* custLbl = L"ThemeCol";
    if (m.settings.useCustomAccent) {
        if (m.settings.customAccentColor == 0x24CCFA) custLbl = L"Cust:Cyan";
        else if (m.settings.customAccentColor == 0xA855F7) custLbl = L"Cust:Vlt";
        else if (m.settings.customAccentColor == 0xFF4D8D) custLbl = L"Cust:Rose";
        else if (m.settings.customAccentColor == 0x22C55E) custLbl = L"Cust:Mint";
        else if (m.settings.customAccentColor == 0xF59E0B) custLbl = L"Cust:Gold";
        else custLbl = L"Custom";
    }
    std::vector<SetDef> sets;
    sets.push_back({kThemes[std::clamp(m.settings.themeIndex, 0, 10)], true, HitAction::SettingTheme, L"Theme: Cycle 11 themes"});
    sets.push_back({m.settings.dockedNotch ? L"Notch" : L"Pill", m.settings.dockedNotch, HitAction::SettingShape, L"Notch vs Pill"});
    sets.push_back({kFsModes[std::clamp(m.settings.fsMode, 0, 2)], m.settings.fsMode != 2, HitAction::SettingFsMode, L"Fullscreen behavior"});
    sets.push_back({m.settings.autoExpandOnHover ? L"Hover" : L"Click", m.settings.autoExpandOnHover, HitAction::SettingHover, L"Open on hover vs click"});
    sets.push_back({m.settings.compactPill ? L"Slim" : L"Std", m.settings.compactPill, HitAction::SettingCompact, L"Compact micro-pill"});
    sets.push_back({kPosModes[std::clamp(m.settings.posMode, 0, 6)], m.settings.posMode != 1, HitAction::SettingPosMode, L"Island position"});
    sets.push_back({m.settings.wallpaperSync ? L"WallSync" : L"FixedCol", m.settings.wallpaperSync, HitAction::SettingWallSync, L"Adaptive color sync"});
    sets.push_back({custLbl, m.settings.useCustomAccent, HitAction::SettingCustomAccent, L"Custom accent color"});
    if (m.monitorCount > 1) {
        wchar_t monLbl[24];
        swprintf_s(monLbl, L"Mon %d", (m.settings.monitorIndex % m.monitorCount) + 1);
        sets.push_back({monLbl, true, HitAction::SettingMonitor, L"Move to next monitor"});
    }
    sets.push_back({m.settings.showHoverTooltips ? L"Tooltips" : L"NoTips", m.settings.showHoverTooltips, HitAction::SettingTooltips, L"Hover tooltips"});
    sets.push_back({m.settings.enablePressFeedback ? L"PressFB" : L"NoPress", m.settings.enablePressFeedback, HitAction::SettingPressFeedback, L"Press feedback"});
    sets.push_back({m.settings.smoothColorTransitions ? L"SmoothClr" : L"Instant", m.settings.smoothColorTransitions, HitAction::SettingSmoothColor, L"Smooth color blend"});
    sets.push_back({m.settings.pulseToMusic ? L"PulseMus" : L"NoPulse", m.settings.pulseToMusic, HitAction::SettingPulseMusic, L"Pulse pill to music"});
    sets.push_back({m.settings.volumeVisualization ? L"VolViz" : L"NoVolV", m.settings.volumeVisualization, HitAction::SettingVolumeViz, L"Volume bar overlay"});
    sets.push_back({m.settings.enableNotifications ? L"Notifs" : L"NoNotif", m.settings.enableNotifications, HitAction::SettingNotifications, L"Notification banners"});
    sets.push_back({m.settings.volumeSliderInPill ? L"VolPill" : L"NoVolP", m.settings.volumeSliderInPill, HitAction::SettingVolumeSliderPill, L"Pill volume control"});
    sets.push_back({m.settings.enableAcrylic ? L"Acrylic" : L"Opaque", m.settings.enableAcrylic, HitAction::SettingAcrylic, L"Glass translucency"});
    sets.push_back({m.settings.showDesktopIcons ? L"DeskIcn" : L"HideIcn", m.settings.showDesktopIcons, HitAction::SettingDesktopIcons, L"Show/hide desktop icons"});
    sets.push_back({m.settings.stealthMode ? L"StealthOn" : L"Stealth", m.settings.stealthMode, HitAction::SettingStealth, L"Hide overlay from Zoom/Teams/OBS (Alt+Shift+S)"});
    sets.push_back({m.settings.launchAtLogin ? L"Autostart" : L"Manual", m.settings.launchAtLogin, HitAction::SettingAutostart, L"Launch at Windows login"});

    int idx = 0;
    for (const auto& s : sets) {
        int row = idx / maxPerRow;
        if (row >= rows) break;
        int col = idx % maxPerRow;
        float x = bar.left + col * (btnW + gap);
        float y = bar.top + row * rowH + 2;
        D2D1_RECT_F sr{x, y, x + btnW, y + btnH};
        bool hov = IsHovered(sr, m.mousePos);
        if (hov) hoverHint = s.hint;
        FillRoundRect(sr, 7.0f, s.on ? WithAlpha(accent, hov ? 0.36f : 0.24f) : (hov ? pal.pillBtnHover : pal.pillBtnBg));
        StrokeRoundRect(sr, 7.0f, hov ? WithAlpha(accent, 0.85f) : (s.on ? WithAlpha(accent, 0.55f) : pal.cardBorder), hov ? 1.2f : 0.9f);
        DrawTextStr(s.lbl, fmtMicro_, sr, pal.textPrimary);
        AddHit(sr, s.act, 0);
        idx++;
    }

    if (hoverHint && m.settings.showHoverTooltips) {
        D2D1_RECT_F hintPill{body.left + 40, bar.top - 22, body.right - 40, bar.top - 2};
        FillRoundRect(hintPill, 6.0f, WithAlpha(pal.bgBot, 0.92f));
        StrokeRoundRect(hintPill, 6.0f, WithAlpha(accent, 0.45f), 0.9f);
        DrawTextStr(hoverHint, fmtMicro_, hintPill, pal.textPrimary);
    }
}

void IslandRenderer::ShowTooltip(const std::wstring& text, const D2D1_RECT_F& rect) {
    tooltip_.text = text;
    tooltip_.rect = rect;
    tooltip_.showTime = std::chrono::steady_clock::now();
    tooltip_.visible = true;
    tooltip_.alpha = 0.0f;
}

void IslandRenderer::HideTooltip() {
    tooltip_.visible = false;
    tooltip_.alpha = 0.0f;
}

void IslandRenderer::UpdateTooltip(float dt) {
    if (tooltip_.visible) {
        auto elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - tooltip_.showTime).count();
        if (elapsed > 0.4f) { // Show after 400ms hover
            float t = std::clamp(tooltip_.alpha, 0.0f, 1.0f);
            float ease = t * t * (3.0f - 2.0f * t); // smoothstep
            tooltip_.alpha = std::min(1.0f, tooltip_.alpha + dt * 8.0f * ease + dt * 2.0f);
        }
    } else {
        float t = std::clamp(tooltip_.alpha, 0.0f, 1.0f);
        float ease = t * t * (3.0f - 2.0f * t);
        tooltip_.alpha = std::max(0.0f, tooltip_.alpha - dt * 10.0f * (0.4f + 0.6f * ease));
        if (tooltip_.alpha <= 0.0f) {
            tooltip_.text.clear();
            tooltip_.rect = D2D1_RECT_F{};
        }
    }
}

void IslandRenderer::TriggerPressFeedback(const D2D1_RECT_F& rect) {
    pressFeedback_.rect = rect;
    pressFeedback_.progress = 1.0f;
    pressFeedback_.active = true;
}

void IslandRenderer::UpdatePressFeedback(float dt) {
    if (pressFeedback_.active) {
        pressFeedback_.progress = std::max(0.0f, pressFeedback_.progress - dt * 8.0f);
        if (pressFeedback_.progress <= 0.0f) {
            pressFeedback_.active = false;
        }
    }
}


void IslandRenderer::DrawAiTab(const RenderModel& m, const D2D1_RECT_F& body) {
    const ThemePalette& pal = smoothPal_;
    D2D1_COLOR_F accent = smoothAccent_;
    bool blink = (static_cast<int>(m.animTimeSec * 2.0) % 2) == 0;

    // Top sub-tab strip + live provider/phase indicator
    static const wchar_t* kSub[] = {L"Ask", L"Copilot", L"Vault", L"Routines", L"Setup"};
    float prvW = 122.0f;
    float subGap = 4.0f;
    float subW = std::max(56.0f, ((body.right - body.left) - prvW - 8.0f - 4.0f * subGap) / 5.0f);
    for (int i = 0; i < 5; ++i) {
        D2D1_RECT_F sr{body.left + i * (subW + subGap), body.top, body.left + i * (subW + subGap) + subW, body.top + 24.0f};
        bool act = (m.aiSubTab == i);
        bool hov = IsHovered(sr, m.mousePos);
        bool copLive = (i == 1 && m.aiState.copilot.active);
        FillRoundRect(sr, 9.0f, copLive ? WithAlpha(D2D1::ColorF(0.96f, 0.30f, 0.38f, 1.0f), act ? 0.36f : 0.22f)
                                        : (act ? WithAlpha(accent, 0.30f) : (hov ? pal.pillBtnHover : pal.pillBtnBg)));
        StrokeRoundRect(sr, 9.0f, copLive ? D2D1::ColorF(0.98f, 0.38f, 0.44f, 0.9f)
                                          : (act ? WithAlpha(accent, 0.72f) : pal.cardBorder), act ? 1.1f : 0.8f);
        DrawTextStr(kSub[i], act ? fmtCenterBold_ : fmtMicro_, sr, act ? pal.textPrimary : pal.textSecondary);
        AddHit(sr, HitAction::AiSubTab, i);
    }

    static const wchar_t* kPrv[] = {L"Gemini", L"OpenAI", L"Claude", L"Ollama", L"Groq"};
    int pIdx = std::clamp(static_cast<int>(m.aiState.provider), 0, 4);
    D2D1_RECT_F prvPill{body.right - prvW, body.top, body.right, body.top + 24.0f};
    FillRoundRect(prvPill, 9.0f, pal.pillBtnBg);
    StrokeRoundRect(prvPill, 9.0f, m.aiState.hasKey ? WithAlpha(accent, 0.45f) : pal.cardBorder, 0.8f);
    std::wstring statusStr = std::wstring(kPrv[pIdx]) + (m.aiState.hasKey ? L" · Ready" : L" · No Key");
    DrawTextStr(statusStr, fmtMicro_, prvPill, m.aiState.hasKey ? pal.textPrimary : pal.textMuted);
    AddHit(prvPill, HitAction::AiCycleProvider, 0);

    D2D1_RECT_F subBody{body.left, body.top + 30.0f, body.right, body.bottom};

    if (m.aiSubTab == 0) {
        // --- SUBTAB 0: ASK BAR, VOICE, DICTATE, POINT LASSO, RED PEN, OCR & ASK FIRST ---
        D2D1_RECT_F inp{subBody.left, subBody.top, subBody.right - 76.0f, subBody.top + 30.0f};
        FillRoundRect(inp, 10.0f, pal.tabTrackBg);
        StrokeRoundRect(inp, 10.0f, (m.editMode == 3) ? accent : pal.cardBorder, (m.editMode == 3) ? 1.3f : 0.9f);
        std::wstring inpTxt = (m.editMode == 3)
            ? (m.editBuffer.empty() ? (blink ? L"Type command or question & Enter|" : L"Type command or question & Enter")
                                    : (m.editBuffer + (blink ? L"|" : L"")))
            : L"Click to ask anything or run a command (e.g. open downloads)...";
        DrawTextStr(inpTxt, fmtSmall_, {inp.left + 10, inp.top, inp.right - 10, inp.bottom},
                    (m.editMode == 3 && !m.editBuffer.empty()) ? pal.textPrimary : pal.textMuted);
        AddHit(inp, HitAction::AiStartEdit, 0);

        bool listening = (m.aiState.phase == AssistantPhase::Listening);
        D2D1_RECT_F micBtn{subBody.right - 70.0f, subBody.top, subBody.right, subBody.top + 30.0f};
        FillRoundRect(micBtn, 10.0f, listening ? WithAlpha(D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f), 0.36f) : WithAlpha(accent, 0.24f));
        StrokeRoundRect(micBtn, 10.0f, listening ? D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f) : accent, 1.0f);
        DrawTextStr(listening ? L"Send Mic" : L"Mic · V", fmtMicro_, micBtn, pal.textPrimary);
        AddHit(micBtn, HitAction::AiToggleVoice, 0);

        // Quick Action row
        struct ActBtn { const wchar_t* lbl; HitAction act; bool hi; };
        bool dictating = (m.aiState.phase == AssistantPhase::Dictating);
        ActBtn acts[] = {
            {dictating ? L"Stop Dict" : L"Dictate · D", HitAction::AiToggleDictate, dictating},
            {L"Point · P", HitAction::AiPointAsk, false},
            {L"Red Pen · K", HitAction::AiRedPen, false},
            {L"OCR · O", HitAction::AiOcrSnip, false},
            {L"Keep Guide", HitAction::AiKeepGuide, false},
            {L"Save Route", HitAction::AiSaveRoutine, false},
            {L"Clear Scr", HitAction::AiClearOverlay, false}
        };
        float aw = (subBody.right - subBody.left - 6 * 5.0f) / 7.0f;
        float ay = subBody.top + 36.0f;
        for (int i = 0; i < 7; ++i) {
            D2D1_RECT_F br{subBody.left + i * (aw + 5.0f), ay, subBody.left + i * (aw + 5.0f) + aw, ay + 24.0f};
            bool hov = IsHovered(br, m.mousePos);
            FillRoundRect(br, 8.0f, acts[i].hi ? WithAlpha(accent, 0.34f) : (hov ? pal.pillBtnHover : pal.pillBtnBg));
            StrokeRoundRect(br, 8.0f, acts[i].hi ? accent : pal.cardBorder, 0.8f);
            DrawTextStr(acts[i].lbl, fmtMicro_, br, pal.textPrimary);
            AddHit(br, acts[i].act, 0);
        }

        // Response / Ask First card
        D2D1_RECT_F card{subBody.left, ay + 30.0f, subBody.right, subBody.bottom};
        DrawGlassCard(card, 14.0f, pal);
        if (m.aiState.askFirst.active) {
            D2D1_COLOR_F warn = D2D1::ColorF(0.98f, 0.72f, 0.28f, 1.0f);
            DrawTextStr(L"ASK FIRST · " + m.aiState.askFirst.title, fmtTitle_,
                        {card.left + 14, card.top + 10, card.right - 14, card.top + 32}, warn);
            DrawTextStr(m.aiState.askFirst.reason, fmtBody_,
                        {card.left + 14, card.top + 36, card.right - 14, card.bottom - 44}, pal.textPrimary);
            D2D1_RECT_F yB{card.left + 14, card.bottom - 38, card.left + 130, card.bottom - 10};
            D2D1_RECT_F nB{card.left + 140, card.bottom - 38, card.left + 246, card.bottom - 10};
            FillRoundRect(yB, 9.0f, WithAlpha(D2D1::ColorF(0.24f, 0.88f, 0.58f, 1.0f), 0.35f));
            DrawTextStr(L"Yes, do it", fmtCenterBold_, yB, pal.textPrimary);
            AddHit(yB, HitAction::AiAskFirstAccept, 0);
            FillRoundRect(nB, 9.0f, pal.pillBtnBg);
            DrawTextStr(L"Not now", fmtCenter_, nB, pal.textSecondary);
            AddHit(nB, HitAction::AiAskFirstDecline, 0);
        } else {
            std::wstring hdr = m.aiState.lastPrompt.empty() ? L"READY · 0ms LOCAL REFLEXES + BYO AI" : (L"ASKED: " + m.aiState.lastPrompt);
            DrawTextStr(hdr, fmtMicro_, {card.left + 14, card.top + 8, card.right - 14, card.top + 24}, accent);
            std::wstring rep = m.aiState.lastReply.empty()
                ? L"Try: \"open downloads\", \"snap left\", \"timer 25 min\", or Copilot Live for calls."
                : m.aiState.lastReply;
            DrawTextStr(rep, fmtSmall_, {card.left + 14, card.top + 26, card.right - 14, card.bottom - 8}, pal.textPrimary);
        }
        return;
    }

    if (m.aiSubTab == 1) {
        // --- SUBTAB 1: CHEATING-DADDY STEALTH MEETING COPILOT ---
        static const wchar_t* kProfiles[] = {L"Interview", L"Coding", L"SysDesign", L"Sales", L"Meeting", L"Custom"};
        int cpIdx = std::clamp(m.aiState.copilot.profile, 0, 5);
        struct CopBtn { std::wstring lbl; float w; HitAction act; bool hi; bool alert; };
        CopBtn btns[] = {
            {m.aiState.copilot.active ? L"Stop Live" : L"Start Live", 1.15f, HitAction::AiCopilotToggle, m.aiState.copilot.active, m.aiState.copilot.active},
            {kProfiles[cpIdx], 1.10f, HitAction::AiCopilotProfile, false, false},
            {m.aiState.copilot.includeMic ? L"Mic: ON" : L"Mic: OFF", 0.90f, HitAction::AiCopilotMic, m.aiState.copilot.includeMic, false},
            {m.aiState.copilot.autoAnswer ? L"Auto: ON" : L"Auto: OFF", 0.95f, HitAction::AiCopilotAuto, m.aiState.copilot.autoAnswer, false},
            {L"Ask Screen·A", 1.25f, HitAction::AiCopilotScreenAsk, m.aiState.copilot.streaming, false},
            {m.settings.stealthMode ? L"StealthOn" : L"Stealth", 0.95f, HitAction::SettingStealth, m.settings.stealthMode, false},
            {m.settings.clickThrough ? L"ClkOn" : L"ClkThru", 0.85f, HitAction::SettingClickThrough, m.settings.clickThrough, false},
            {L"Context", 0.85f, HitAction::AiCopilotContext, false, false}
        };
        float gap = 4.0f;
        float totW = 0.0f;
        for (const auto& b : btns) totW += b.w;
        float availW = (subBody.right - subBody.left) - 7.0f * gap;
        float cx = subBody.left;
        for (const auto& b : btns) {
            float bw = availW * (b.w / totW);
            D2D1_RECT_F br{cx, subBody.top, cx + bw, subBody.top + 24.0f};
            bool hov = IsHovered(br, m.mousePos);
            D2D1_COLOR_F bg = b.alert ? WithAlpha(D2D1::ColorF(0.96f, 0.30f, 0.38f, 1.0f), 0.34f)
                            : (b.hi ? WithAlpha(accent, 0.30f) : (hov ? pal.pillBtnHover : pal.pillBtnBg));
            D2D1_COLOR_F bd = b.alert ? D2D1::ColorF(0.98f, 0.36f, 0.44f, 0.95f)
                            : (b.hi ? accent : pal.cardBorder);
            FillRoundRect(br, 7.0f, bg);
            StrokeRoundRect(br, 7.0f, bd, b.hi ? 1.1f : 0.8f);
            DrawTextStr(b.lbl, fmtMicro_, br, pal.textPrimary);
            AddHit(br, b.act, 0);
            cx += bw + gap;
        }

        // Live status + transcript strip
        D2D1_RECT_F trBar{subBody.left, subBody.top + 28.0f, subBody.right, subBody.top + 50.0f};
        FillRoundRect(trBar, 8.0f, pal.tabTrackBg);
        StrokeRoundRect(trBar, 8.0f, pal.cardBorder, 0.8f);
        D2D1_COLOR_F dotCol = m.aiState.copilot.streaming ? D2D1::ColorF(0.98f, 0.72f, 0.24f, 1.0f)
                            : (m.aiState.copilot.active ? D2D1::ColorF(0.28f, 0.92f, 0.60f, 1.0f) : pal.textMuted);
        brush_->SetColor(dotCol);
        dc_->FillEllipse(D2D1::Ellipse({trBar.left + 12.0f, (trBar.top + trBar.bottom) * 0.5f}, 3.5f, 3.5f), brush_.Get());
        std::wstring trLine = m.aiState.copilot.liveTranscript.empty()
            ? m.aiState.copilot.statusText
            : (m.aiState.copilot.statusText + L" · \"" + m.aiState.copilot.liveTranscript + L"\"");
        DrawTextStr(trLine, fmtMicro_, {trBar.left + 22.0f, trBar.top, trBar.right - 10.0f, trBar.bottom}, pal.textSecondary);

        // Teleprompter live streamed answer box
        D2D1_RECT_F card{subBody.left, subBody.top + 54.0f, subBody.right, subBody.bottom};
        DrawGlassCard(card, 12.0f, pal);
        DrawTextStr(m.aiState.copilot.streaming ? L"STREAMING ANSWER..." : L"LIVE TELEPROMPTER", fmtMicro_,
                    {card.left + 12.0f, card.top + 6.0f, card.right - 120.0f, card.top + 22.0f}, accent);

        D2D1_RECT_F upR{card.right - 112.0f, card.top + 5.0f, card.right - 84.0f, card.top + 23.0f};
        D2D1_RECT_F dnR{card.right - 80.0f, card.top + 5.0f, card.right - 52.0f, card.top + 23.0f};
        D2D1_RECT_F cpR{card.right - 48.0f, card.top + 5.0f, card.right - 10.0f, card.top + 23.0f};
        FillRoundRect(upR, 6.0f, pal.pillBtnBg); DrawTextStr(L"▲", fmtMicro_, upR, pal.textSecondary); AddHit(upR, HitAction::AiCopilotScroll, -1);
        FillRoundRect(dnR, 6.0f, pal.pillBtnBg); DrawTextStr(L"▼", fmtMicro_, dnR, pal.textSecondary); AddHit(dnR, HitAction::AiCopilotScroll, 1);
        FillRoundRect(cpR, 6.0f, WithAlpha(accent, 0.24f)); DrawTextStr(L"Copy", fmtMicro_, cpR, pal.textPrimary); AddHit(cpR, HitAction::AiCopilotCopy, 0);

        D2D1_RECT_F txtClip{card.left + 12.0f, card.top + 24.0f, card.right - 12.0f, card.bottom - 8.0f};
        std::wstring ans = m.aiState.copilot.liveAnswer.empty()
            ? L"Stealth Capture-Hide: Alt+Shift+S · Click-Through: Alt+Shift+C · Screen Analyze: Alt+Shift+A\nClick 'Start Live' to continuously capture Zoom/Teams/Meet system audio (WASAPI loopback) and stream talking points here."
            : m.aiState.copilot.liveAnswer;
        dc_->PushAxisAlignedClip(txtClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float scrollY = std::max(0.0f, m.aiState.copilot.answerScroll);
        D2D1_RECT_F drawArea{txtClip.left, txtClip.top - scrollY, txtClip.right, txtClip.top - scrollY + 2400.0f};
        DrawTextStr(ans, fmtSmall_, drawArea, m.aiState.copilot.liveAnswer.empty() ? pal.textMuted : pal.textPrimary);
        dc_->PopAxisAlignedClip();
        return;
    }

    if (m.aiSubTab == 2) {
        // --- SUBTAB 1: CONSTELLATION MAP + LOCAL FOLDERS + DEADLINES + WEB WATCHES ---
        D2D1_RECT_F mapBox{subBody.left, subBody.top, subBody.left + 260.0f, subBody.bottom};
        DrawGlassCard(mapBox, 14.0f, pal);
        DrawTextStr(L"Constellation Vault Map", fmtMicro_, {mapBox.left + 12, mapBox.top + 6, mapBox.right - 12, mapBox.top + 22}, accent);

        D2D1_RECT_F graph{mapBox.left + 10, mapBox.top + 24, mapBox.right - 10, mapBox.bottom - 8};
        float gw = graph.right - graph.left;
        float gh = graph.bottom - graph.top;
        // Draw constellation edges first
        for (const auto& nd : m.constellation) {
            if (nd.parentIdx >= 0 && nd.parentIdx < static_cast<int>(m.constellation.size())) {
                const auto& par = m.constellation[nd.parentIdx];
                D2D1_COLOR_F ec = nd.lit ? WithAlpha(accent, 0.72f) : WithAlpha(pal.textMuted, 0.24f);
                brush_->SetColor(ec);
                dc_->DrawLine(D2D1::Point2F(graph.left + par.x * gw, graph.top + par.y * gh),
                              D2D1::Point2F(graph.left + nd.x * gw, graph.top + nd.y * gh),
                              brush_.Get(), nd.lit ? 1.5f : 0.8f);
            }
        }
        // Draw constellation stars
        for (const auto& nd : m.constellation) {
            float nx = graph.left + nd.x * gw;
            float ny = graph.top + nd.y * gh;
            float rad = (nd.kind == 0) ? 4.5f : 3.2f;
            D2D1_COLOR_F nc = nd.lit ? D2D1::ColorF(0.98f, 0.82f, 0.36f, 1.0f)
                                     : (nd.kind == 2 ? D2D1::ColorF(0.98f, 0.45f, 0.45f, 0.9f) : accent);
            if (nd.lit) {
                brush_->SetColor(WithAlpha(nc, 0.28f));
                dc_->FillEllipse(D2D1::Ellipse({nx, ny}, rad + 4.5f, rad + 4.5f), brush_.Get());
            }
            brush_->SetColor(nc);
            dc_->FillEllipse(D2D1::Ellipse({nx, ny}, rad, rad), brush_.Get());
            DrawTextStr(nd.label, fmtMicro_, {nx - 34, ny + 4, nx + 34, ny + 18}, nd.lit ? pal.textPrimary : pal.textMuted);
        }

        // Right column: Folders + Deadlines + Page Watches
        D2D1_RECT_F right{mapBox.right + 10.0f, subBody.top, subBody.right, subBody.bottom};
        DrawGlassCard(right, 14.0f, pal);
        D2D1_RECT_F addF{right.left + 10, right.top + 8, right.left + 86, right.top + 28};
        D2D1_RECT_F addW{right.left + 94, right.top + 8, right.left + 190, right.top + 28};
        D2D1_RECT_F pollW{right.right - 84, right.top + 8, right.right - 10, right.top + 28};
        FillRoundRect(addF, 7.0f, WithAlpha(accent, 0.24f)); DrawTextStr(L"+ Folder", fmtMicro_, addF, pal.textPrimary); AddHit(addF, HitAction::AiAddFolder, 0);
        FillRoundRect(addW, 7.0f, pal.pillBtnBg); DrawTextStr(L"+ Watch URL", fmtMicro_, addW, pal.textPrimary); AddHit(addW, HitAction::AiAddWatchFromClip, 0);
        FillRoundRect(pollW, 7.0f, pal.pillBtnBg); DrawTextStr(L"Check Now", fmtMicro_, pollW, pal.textSecondary); AddHit(pollW, HitAction::AiPollWatches, 0);

        float y = right.top + 34.0f;
        for (size_t i = 0; i < std::min<size_t>(m.vaultFolders.size(), 2); ++i) {
            D2D1_RECT_F r{right.left + 10, y, right.right - 10, y + 20};
            FillRoundRect(r, 6.0f, m.vaultFolders[i].enabled ? WithAlpha(accent, 0.14f) : pal.pillBtnBg);
            DrawTextStr(L"Folder: " + m.vaultFolders[i].label + L" (" + std::to_wstring(m.vaultFolders[i].fileCount) + L")",
                        fmtMicro_, {r.left + 8, r.top, r.right - 46, r.bottom}, pal.textPrimary);
            AddHit({r.left, r.top, r.right - 24, r.bottom}, HitAction::AiToggleFolder, static_cast<int>(i));
            D2D1_RECT_F del{r.right - 22, r.top, r.right, r.bottom};
            DrawTextStr(L"×", fmtCenter_, del, pal.textMuted);
            AddHit(del, HitAction::AiRemoveFolder, static_cast<int>(i));
            y += 23.0f;
        }
        for (size_t i = 0; i < std::min<size_t>(m.watches.size(), 2); ++i) {
            D2D1_RECT_F r{right.left + 10, y, right.right - 10, y + 20};
            FillRoundRect(r, 6.0f, m.watches[i].changed ? WithAlpha(D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f), 0.25f) : pal.pillBtnBg);
            std::wstring wl = (m.watches[i].changed ? L"[UPDATED] " : L"Watch: ") + m.watches[i].label;
            DrawTextStr(wl, fmtMicro_, {r.left + 8, r.top, r.right - 26, r.bottom}, pal.textPrimary);
            AddHit({r.left, r.top, r.right - 24, r.bottom}, HitAction::AiClearWatchFlag, static_cast<int>(i));
            D2D1_RECT_F del{r.right - 22, r.top, r.right, r.bottom};
            DrawTextStr(L"×", fmtCenter_, del, pal.textMuted);
            AddHit(del, HitAction::AiRemoveWatch, static_cast<int>(i));
            y += 23.0f;
        }
        for (size_t i = 0; i < m.vaultDeadlines.size() && y + 20.0f <= right.bottom - 4.0f; ++i) {
            const auto& d = m.vaultDeadlines[i];
            D2D1_RECT_F r{right.left + 10, y, right.right - 10, y + 20};
            FillRoundRect(r, 6.0f, d.isCrunch ? WithAlpha(D2D1::ColorF(0.98f, 0.45f, 0.35f, 1.0f), 0.20f) : pal.tabTrackBg);
            std::wstring dl = (d.done ? L"[✓] " : L"[ ] ") + d.dateIso + L" · " + d.course + L": " + d.title;
            DrawTextStr(dl, fmtMicro_, {r.left + 6, r.top, r.right - 6, r.bottom}, d.done ? pal.textMuted : pal.textPrimary);
            AddHit(r, HitAction::AiToggleDeadline, static_cast<int>(i));
            y += 23.0f;
        }
        return;
    }

    if (m.aiSubTab == 3) {
        // --- SUBTAB 3: ROUTINES, MORNING ROUTINE, FADING GUIDES & SPEAKING COACH ---
        D2D1_RECT_F left{subBody.left, subBody.top, subBody.left + 278.0f, subBody.bottom};
        DrawGlassCard(left, 14.0f, pal);
        DrawTextStr(L"Morning & Routines", fmtMicro_, {left.left + 10, left.top + 6, left.right - 124, left.top + 24}, accent);

        static const wchar_t* kMModes[] = {L"Auto 5s", L"Ask 1st", L"Manual"};
        D2D1_RECT_F mRun{left.right - 120, left.top + 6, left.right - 64, left.top + 26};
        D2D1_RECT_F mMode{left.right - 60, left.top + 6, left.right - 8, left.top + 26};
        FillRoundRect(mRun, 7.0f, WithAlpha(accent, 0.24f)); DrawTextStr(L"Morning", fmtMicro_, mRun, pal.textPrimary); AddHit(mRun, HitAction::AiRunMorning, 0);
        FillRoundRect(mMode, 7.0f, pal.pillBtnBg); DrawTextStr(kMModes[std::clamp(m.morning.mode, 0, 2)], fmtMicro_, mMode, pal.textSecondary); AddHit(mMode, HitAction::AiCycleMorningMode, 0);

        float y = left.top + 34.0f;
        for (size_t i = 0; i < std::min<size_t>(m.routines.size(), 3); ++i) {
            D2D1_RECT_F rr{left.left + 10, y, left.right - 10, y + 26};
            FillRoundRect(rr, 8.0f, pal.pillBtnBg);
            DrawTextStr(m.routines[i].name, fmtSmall_, {rr.left + 10, rr.top, rr.right - 74, rr.bottom}, pal.textPrimary);
            D2D1_RECT_F runR{rr.right - 70, rr.top + 3, rr.right - 26, rr.bottom - 3};
            D2D1_RECT_F delR{rr.right - 22, rr.top + 3, rr.right - 4, rr.bottom - 3};
            FillRoundRect(runR, 6.0f, WithAlpha(accent, 0.28f)); DrawTextStr(L"Run", fmtMicro_, runR, pal.textPrimary); AddHit(runR, HitAction::AiRunRoutine, static_cast<int>(i));
            DrawTextStr(L"×", fmtCenter_, delR, pal.textMuted); AddHit(delR, HitAction::AiDeleteRoutine, static_cast<int>(i));
            y += 30.0f;
        }
        DrawTextStr(L"Local Diary (\"where did I leave off\")", fmtMicro_, {left.left + 12, y + 4, left.right - 12, y + 20}, accent);
        y += 22.0f;
        for (size_t i = 0; i < std::min<size_t>(m.diary.size(), 2) && y + 18.0f <= left.bottom - 4.0f; ++i) {
            DrawTextStr(m.diary[i].timeStr + L" · " + m.diary[i].prompt, fmtMicro_,
                        {left.left + 12, y, left.right - 12, y + 18}, pal.textSecondary);
            y += 18.0f;
        }

        // Right: Speaking Coach + Fading Guides
        D2D1_RECT_F right{left.right + 10.0f, subBody.top, subBody.right, subBody.bottom};
        DrawGlassCard(right, 14.0f, pal);
        static const wchar_t* kTracks[] = {L"Pitch", L"Interview", L"Story", L"Everyday"};
        DrawTextStr(L"Speaking Practice (My Growth)", fmtMicro_, {right.left + 12, right.top + 6, right.right - 10, right.top + 22}, accent);

        D2D1_RECT_F trB{right.left + 10, right.top + 28, right.left + 84, right.top + 50};
        D2D1_RECT_F mnB{right.left + 90, right.top + 28, right.left + 132, right.top + 50};
        D2D1_RECT_F goB{right.left + 138, right.top + 28, right.right - 10, right.top + 50};
        FillRoundRect(trB, 7.0f, pal.pillBtnBg); DrawTextStr(kTracks[std::clamp(m.aiState.coach.trackIdx, 0, 3)], fmtMicro_, trB, pal.textPrimary); AddHit(trB, HitAction::AiCycleCoachTrack, 0);
        FillRoundRect(mnB, 7.0f, pal.pillBtnBg); DrawTextStr(std::to_wstring(m.aiState.coach.durationMin) + L"m", fmtMicro_, mnB, pal.textPrimary); AddHit(mnB, HitAction::AiCycleCoachMins, 0);
        FillRoundRect(goB, 7.0f, m.aiState.coach.active ? WithAlpha(D2D1::ColorF(0.98f, 0.36f, 0.42f, 1.0f), 0.30f) : WithAlpha(accent, 0.28f));
        DrawTextStr(m.aiState.coach.active ? L"Stop Practice" : L"Start Practice", fmtMicro_, goB, pal.textPrimary);
        AddHit(goB, HitAction::AiToggleCoach, 0);

        std::wstring coachTxt = m.aiState.coach.lastStrength.empty()
            ? L"Speak via Mic · V for 1 strength + 1 next-try tip."
            : (L"Strength: " + m.aiState.coach.lastStrength + L"\nNext try: " + m.aiState.coach.lastTip);
        DrawTextStr(coachTxt, fmtMicro_, {right.left + 12, right.top + 56, right.right - 12, right.top + 104}, pal.textSecondary);

        float gy = right.top + 108.0f;
        DrawTextStr(L"Fading Walkthrough Guides", fmtMicro_, {right.left + 12, gy, right.right - 12, gy + 16}, accent);
        gy += 18.0f;
        for (size_t i = 0; i < std::min<size_t>(m.guides.size(), 2) && gy + 20.0f <= right.bottom - 4.0f; ++i) {
            const auto& g = m.guides[i];
            const wchar_t* st = (g.completions == 0) ? L"Lasso" : ((g.completions == 1) ? L"Hint" : L"Faded");
            DrawTextStr(g.title + L" [" + st + L"]", fmtMicro_, {right.left + 12, gy, right.right - 34, gy + 18}, pal.textPrimary);
            D2D1_RECT_F del{right.right - 26, gy, right.right - 8, gy + 18};
            DrawTextStr(L"×", fmtCenter_, del, pal.textMuted); AddHit(del, HitAction::AiRemoveGuide, static_cast<int>(i));
            gy += 20.0f;
        }
        return;
    }

    // --- SUBTAB 4: SETUP, BYO ENCRYPTED KEYS, STEALTH, THEME.JSON & PLUGINS ---
    D2D1_RECT_F card{subBody.left, subBody.top, subBody.right, subBody.bottom};
    DrawGlassCard(card, 14.0f, pal);
    DrawTextStr(L"Provider, Encrypted BYO Key (DPAPI), Stealth & Themes/Plugins", fmtMicro_,
                {card.left + 14, card.top + 8, card.right - 14, card.top + 24}, accent);

    D2D1_RECT_F pB{card.left + 14, card.top + 28, card.left + 198, card.top + 54};
    D2D1_RECT_F kB{card.left + 206, card.top + 28, card.left + 356, card.top + 54};
    D2D1_RECT_F hB{card.left + 364, card.top + 28, card.left + 448, card.top + 54};
    D2D1_RECT_F vB{card.left + 456, card.top + 28, card.right - 14, card.top + 54};

    FillRoundRect(pB, 9.0f, pal.pillBtnBg);
    DrawTextStr(std::wstring(kPrv[pIdx]) + L" (" + m.aiState.modelName + L")", fmtMicro_, pB, pal.textPrimary);
    AddHit(pB, HitAction::AiCycleProvider, 0);

    FillRoundRect(kB, 9.0f, WithAlpha(accent, 0.28f));
    DrawTextStr(m.aiState.hasKey ? L"Update Key (Paste)" : L"Paste Key from Clipboard", fmtMicro_, kB, pal.textPrimary);
    AddHit(kB, HitAction::AiPasteKey, 0);

    FillRoundRect(hB, 9.0f, m.aiState.handsEnabled ? WithAlpha(D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f), 0.30f) : pal.pillBtnBg);
    DrawTextStr(m.aiState.handsEnabled ? L"Hands: ON" : L"Hands: OFF", fmtMicro_, hB, pal.textPrimary);
    AddHit(hB, HitAction::AiToggleHands, 0);

    FillRoundRect(vB, 9.0f, m.aiState.voiceReply ? WithAlpha(accent, 0.24f) : pal.pillBtnBg);
    DrawTextStr(m.aiState.voiceReply ? L"Voice: ON" : L"Voice: OFF", fmtMicro_, vB, pal.textPrimary);
    AddHit(vB, HitAction::AiToggleVoiceReply, 0);

    // Row 2: Whisper, Stealth, Click-Through, Opacity, theme.json
    D2D1_RECT_F wB{card.left + 14, card.top + 60, card.left + 178, card.top + 84};
    FillRoundRect(wB, 8.0f, m.whisperAvailable ? WithAlpha(D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f), 0.24f) : WithAlpha(accent, 0.22f));
    DrawTextStr(m.whisperDownloading ? L"Whisper: Downloading..." : (m.whisperAvailable ? L"Whisper Offline: Ready" : L"Install Offline Whisper"),
                fmtMicro_, wB, pal.textPrimary);
    AddHit(wB, HitAction::AiInstallWhisper, 0);

    D2D1_RECT_F stB{card.left + 184, card.top + 60, card.left + 266, card.top + 84};
    D2D1_RECT_F ctB{card.left + 272, card.top + 60, card.left + 356, card.top + 84};
    D2D1_RECT_F opB{card.left + 362, card.top + 60, card.left + 448, card.top + 84};
    D2D1_RECT_F thB{card.left + 454, card.top + 60, card.right - 14, card.top + 84};

    FillRoundRect(stB, 8.0f, m.settings.stealthMode ? WithAlpha(D2D1::ColorF(0.28f, 0.90f, 0.58f, 1.0f), 0.30f) : pal.pillBtnBg);
    DrawTextStr(m.settings.stealthMode ? L"Stealth: ON" : L"Stealth: OFF", fmtMicro_, stB, pal.textPrimary);
    AddHit(stB, HitAction::SettingStealth, 0);

    FillRoundRect(ctB, 8.0f, m.settings.clickThrough ? WithAlpha(accent, 0.30f) : pal.pillBtnBg);
    DrawTextStr(m.settings.clickThrough ? L"ClkThru: ON" : L"ClkThru: OFF", fmtMicro_, ctB, pal.textPrimary);
    AddHit(ctB, HitAction::SettingClickThrough, 0);

    wchar_t opaLbl[24];
    swprintf_s(opaLbl, L"Alpha: %d%%", static_cast<int>(std::lround(m.settings.stealthOpacity * 100.0f)));
    FillRoundRect(opB, 8.0f, pal.pillBtnBg);
    DrawTextStr(opaLbl, fmtMicro_, opB, pal.textSecondary);
    AddHit(opB, HitAction::SettingStealthOpacity, 0);

    FillRoundRect(thB, 8.0f, m.userThemeEnabled ? WithAlpha(accent, 0.28f) : pal.pillBtnBg);
    DrawTextStr(L"theme.json", fmtMicro_, thB, pal.textPrimary);
    AddHit(thB, HitAction::OpenUserTheme, 0);

    float infoTop = card.top + 90.0f;
    if (!m.userPlugins.empty()) {
        float px = card.left + 14.0f;
        for (size_t pi = 0; pi < std::min<size_t>(m.userPlugins.size(), 4); ++pi) {
            float pw = 122.0f;
            D2D1_RECT_F pr{px, infoTop, px + pw, infoTop + 22.0f};
            if (pr.right > card.right - 14.0f) break;
            FillRoundRect(pr, 7.0f, WithAlpha(accent, 0.20f));
            DrawTextStr(L"Plugin: " + m.userPlugins[pi].title, fmtMicro_, pr, pal.textPrimary);
            AddHit(pr, HitAction::RunUserPlugin, static_cast<int>(pi));
            px += pw + 6.0f;
        }
        infoTop += 26.0f;
    }

    DrawTextStr(
        L"Hotkeys: Ctrl+Alt Hold (Voice) · Ctrl+Win/Alt+X (Dictate) · Alt+` (Expand) · Alt+Q (Lasso)\n"
        L"Copilot: Alt+Shift+S (Stealth Hide) · Alt+Shift+C (Click-Through) · Alt+Shift+A (Screen) · Alt+Shift+O (OCR)",
        fmtMicro_, {card.left + 14, infoTop, card.right - 14, card.bottom - 6}, pal.textSecondary);
}
