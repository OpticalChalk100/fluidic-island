#pragma once
#include "common.hpp"
#include <functional>

class BrightnessController {
public:
    BrightnessController();
    ~BrightnessController();

    int Adjust(int deltaPct, HMONITOR mon);
    int GetPercent() const { return cachedPct_; }

private:
    int ReadInitial(HMONITOR mon);
    void ApplyAsync(int targetPct, HMONITOR mon);

    mutable std::mutex mu_;
    int cachedPct_ = 75;
    bool initialized_ = false;
};

class LyricsClient {
public:
    LyricsClient();
    ~LyricsClient();

    void RequestTrack(const std::wstring& title, const std::wstring& artist);
    void GetSnapshot(std::vector<LyricLine>& outLines, bool& outLoading) const;

private:
    mutable std::mutex mu_;
    std::wstring currentKey_;
    std::vector<LyricLine> lines_;
    bool loading_ = false;
};

bool EncodeQrMatrix(const std::string& text, std::vector<uint8_t>& outModules, int& outSize);

class PhoneShareServer {
public:
    using OnFilesCb = std::function<void(const std::vector<std::wstring>&)>;
    using OnTextCb = std::function<void(const std::wstring&)>;
    using GetShelfCb = std::function<std::vector<ShelfItem>()>;

    PhoneShareServer();
    ~PhoneShareServer();

    bool Start(const std::wstring& shelfDir, OnFilesCb onFiles, OnTextCb onText, GetShelfCb getShelf);
    void Stop();

    bool IsRunning() const { return running_; }
    std::wstring GetUrl() const { return url_; }
    const std::vector<uint8_t>& GetQrModules() const { return qrModules_; }
    int GetQrSize() const { return qrSize_; }

private:
    void ServerLoop();
    void HandleClient(uintptr_t clientSock);

    std::wstring shelfDir_;
    OnFilesCb onFiles_;
    OnTextCb onText_;
    GetShelfCb getShelf_;

    uintptr_t listenSock_ = ~uintptr_t(0);
    HANDLE thread_ = nullptr;
    volatile bool running_ = false;
    std::wstring url_;
    std::string token_;
    std::vector<uint8_t> qrModules_;
    int qrSize_ = 0;
};

class CameraMirror {
public:
    CameraMirror();
    ~CameraMirror();

    bool Start();
    void Stop();
    bool IsRunning() const { return running_; }
    bool GetFrame(std::vector<uint8_t>& outBgra, int& outW, int& outH, uint64_t& outVer) const;

private:
    void CaptureLoop();

    mutable std::mutex mu_;
    std::vector<uint8_t> frame_;
    int width_ = 0;
    int height_ = 0;
    uint64_t frameVer_ = 0;
    volatile bool running_ = false;
    HANDLE stopEvent_ = nullptr;
    HANDLE thread_ = nullptr;
};

class WeatherMonitor {
public:
    WeatherMonitor();
    ~WeatherMonitor();

    void Refresh(bool force = false);
    WeatherInfo GetSnapshot() const;

private:
    mutable std::mutex mu_;
    WeatherInfo info_;
    std::chrono::steady_clock::time_point lastFetch_{};
    bool hasFetched_ = false;
};

bool SampleWallpaperAccent(D2D1_COLOR_F& outColor);
bool SampleFluidicWallPalette(int kind, int shaderIdx, const std::wstring& mediaPath,
                            D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary);

// Three-layer theme blending helpers
inline D2D1_COLOR_F LerpColorF(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
        a.a + (b.a - a.a) * t);
}

// Sample screen/video frame palette from center of foreground window
bool SampleScreenPalette(HWND hwnd, D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary);

// Extract dual palette from cover art (WIC bitmap bytes)
bool ExtractDualPaletteFromWic(const uint8_t* artBytes, size_t artByteCount,
                               D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary);

// Smooth exponential blend factor update
inline void SmoothBlend(float& cur, float want, float dt, float upRate, float downRate) {
    float rate = (want > cur) ? upRate : downRate;
    cur += (want - cur) * (1.0f - std::exp(-dt * rate));
    cur = std::clamp(cur, 0.0f, 1.0f);
}

