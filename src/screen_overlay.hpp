#pragma once
#include "common.hpp"

struct PointInspection {
    bool ok = false;
    bool blockedPassword = false;
    POINT cursorPx{};
    RECT targetRectPx{};
    RECT captureRectPx{};
    std::wstring elementName;
    std::wstring appTitle;
    std::vector<uint8_t> jpegBytes;
};

struct RedPenMark {
    RECT rectPx{};
    std::wstring note;
};

struct ScreenContextSnapshot {
    bool ok = false;
    bool blockedPassword = false;
    HWND targetWindow = nullptr;
    std::wstring windowTitle;
    RECT rectPx{};
    std::wstring controlsSummary;
    std::vector<uint8_t> jpegBytes;
};

class ScreenOverlay {
public:
    ScreenOverlay();
    ~ScreenOverlay();

    bool Init(HINSTANCE hInst);
    void Shutdown();

    void SetAccentColor(D2D1_COLOR_F accent);
    void SetHandsGlow(bool active);
    void ShowLasso(POINT islandAnchorPx, const RECT& targetRectPx,
                   const std::wstring& title, const std::wstring& body,
                   int stepIdx = 0, int stepTotal = 0, int fadeMode = 0, float durationSec = 10.0f);
    void ShowRedPen(const std::vector<RedPenMark>& marks, float durationSec = 14.0f);
    void ClearAnnotations();
    void ClearAll();

    void Tick(float dtSec, double animSec);
    bool HasActiveVisuals() const;
    HWND GetHwnd() const { return hwnd_; }

    // Safe capture helpers with UIA password-field protection
    bool InspectAndCapturePoint(POINT cursorPx, HWND excludeIsland, PointInspection& out);
    bool CaptureForegroundJpeg(HWND excludeIsland, std::vector<uint8_t>& outJpeg, RECT& outRectPx, bool& outBlockedPassword);
    bool CaptureScreenForAssistant(HWND excludeIsland, ScreenContextSnapshot& out);
    static bool FindElementPointByName(HWND targetWin, const std::wstring& queryName, POINT& outCenterPx);
    static bool IsFocusedElementEditable(bool& outIsPassword, HWND& outFgHwnd);

private:
    static LRESULT CALLBACK WndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp);
    bool EnsureRenderSurface(int w, int h);
    void Render();
    static bool CaptureRectToJpeg(const RECT& rc, std::vector<uint8_t>& outJpeg, int maxWidthPx = 0);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    int monX_ = 0, monY_ = 0, monW_ = 1920, monH_ = 1080;
    float dpiScale_ = 1.0f;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int physW_ = 0, physH_ = 0;

    ComPtr<ID2D1Factory> d2dFactory_;
    ComPtr<ID2D1DCRenderTarget> dc_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteTextFormat> fmtTitle_;
    ComPtr<IDWriteTextFormat> fmtBody_;
    ComPtr<ID2D1SolidColorBrush> brush_;

    D2D1_COLOR_F accent_{0.20f, 0.80f, 0.98f, 1.0f};
    bool handsGlow_ = false;
    float handsGlowAlpha_ = 0.0f;
    double animSec_ = 0.0;

    bool lassoActive_ = false;
    float lassoRemaining_ = 0.0f;
    float lassoAnim_ = 0.0f;
    POINT islandAnchorPx_{};
    RECT targetRectPx_{};
    std::wstring lassoTitle_;
    std::wstring lassoBody_;
    int lassoStepIdx_ = 0;
    int lassoStepTotal_ = 0;
    int lassoFadeMode_ = 0; // 0=Lasso+Bubble, 1=Ring+Hint, 2=Brief check

    std::vector<RedPenMark> redMarks_;
    float redPenRemaining_ = 0.0f;
};
