#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwrite_1.h>
#include <wincodec.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ComPtr() = default;
    ComPtr(T* p) : ptr(p) {}
    ComPtr(const ComPtr& o) : ptr(o.ptr) { if (ptr) ptr->AddRef(); }
    ComPtr(ComPtr&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    ~ComPtr() { Reset(); }
    ComPtr& operator=(const ComPtr& o) {
        if (this != &o) {
            if (o.ptr) o.ptr->AddRef();
            Reset();
            ptr = o.ptr;
        }
        return *this;
    }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            ptr = o.ptr;
            o.ptr = nullptr;
        }
        return *this;
    }
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T* Get() const { return ptr; }
    operator T*() const { return ptr; }
    T** Put() { Reset(); return &ptr; }
    void** PutVoid() { return reinterpret_cast<void**>(Put()); }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring JsonEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        switch (c) {
            case L'"': out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (c >= 0x20) out += c;
                break;
        }
    }
    return out;
}

inline std::wstring GetDataDir() {
    wchar_t envBuf[MAX_PATH]{};
    DWORD en = GetEnvironmentVariableW(L"FLUIDIC_ISLAND_DATA_DIR", envBuf, MAX_PATH);
    if (en > 0 && en < MAX_PATH) {
        CreateDirectoryW(envBuf, nullptr);
        return envBuf;
    }
    wchar_t* appData = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appData)) && appData) {
        dir = std::wstring(appData) + L"\\FluidicIsland";
        CoTaskMemFree(appData);
    } else {
        dir = L".";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

struct Spring {
    float val = 0.0f;
    float vel = 0.0f;
    float target = 0.0f;

    void Snap(float v) { val = target = v; vel = 0.0f; }

    // Critically damped on close (zeta=0.96), smooth organic settle on open (zeta=0.84)
    bool Step(float dt, float freq = 16.0f, float zeta = 0.78f) {
        dt = std::clamp(dt, 0.001f, 0.033f);
        float scale = std::max(1.0f, std::fabs(target));
        float epsX = 0.0015f * scale;
        float epsV = 0.015f * scale;
        int steps = (dt > 0.009f) ? 2 : 1;
        float h = dt / static_cast<float>(steps);
        float k = freq * freq;
        float c = 2.0f * zeta * freq;
        for (int s = 0; s < steps; ++s) {
            float x = val - target;
            if (std::fabs(x) < epsX && std::fabs(vel) < epsV) {
                val = target;
                vel = 0.0f;
                return false;
            }
            float acc = -k * x - c * vel;
            vel += acc * h;
            val += vel * h;
        }
        if (std::fabs(val - target) < epsX && std::fabs(vel) < epsV) {
            val = target;
            vel = 0.0f;
            return false;
        }
        return true;
    }
};

enum class IslandTab : int {
    Now = 0,
    Media = 1,
    System = 2,
    Shelf = 3,
    Clipboard = 4,
    Timers = 5,
    Notes = 6,
    AI = 7,
    Count = 8
};

struct AudioOutputDevice {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

struct LyricLine {
    double timeSec = 0.0;
    std::wstring text;
};

struct MediaInfo {
    bool hasSession = false;
    bool isPlaying = false;
    bool isMusic = false; // true only for dedicated music playback (e.g., Spotify), false for YouTube/video/series
    std::wstring title;
    std::wstring artist;
    std::wstring appId;
    double startTimeSec = 0.0;
    double positionSec = 0.0;
    double durationSec = 0.0;
    double playbackRate = 1.0;
    std::vector<uint8_t> artBytes;
    uint64_t artVersion = 0;
    float masterVolume = 0.5f;
    bool masterMuted = false;
    bool micMuted = false;
    bool micActive = false;
    std::vector<AudioOutputDevice> outputs;
    std::wstring activeOutputId;
    std::wstring activeOutputName;
    std::array<float, 6> spectrum{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float beatEnergy = 0.0f;

	// Video-frame accent color — dominant color from current video/cover art frame
	bool videoAccentAvailable = false;
	D2D1_COLOR_F videoAccentColor = D2D1::ColorF(0.35f, 0.80f, 1.00f, 1.0f);

		// Song cover art dual palette (for theme blending)
		bool songColorsAvailable = false;
		D2D1_COLOR_F songPrimary{0.35f, 0.80f, 1.00f, 1.0f};
		D2D1_COLOR_F songSecondary{0.42f, 0.56f, 0.98f, 1.0f};

		bool dockFollowVideo = true; // sample video frame colors when playing video

};

struct BluetoothDeviceBattery {
    std::wstring name;
    int percent = -1;
};

struct AiToolStatus {
    bool antigravityRunning = false;
    bool cliPresent = false;
    int sessionCount = 0;
    int recent24hSessions = 0;
    std::wstring latestChatTitle;
    std::wstring activeModelHint;
};

struct DevPortEntry {
    uint16_t port = 0;
    uint32_t pid = 0;
    std::wstring processName;
};

struct WeatherInfo {
    bool ready = false;
    bool loading = false;
    double tempC = 0.0;
    int weatherCode = 0;
    bool isDay = true;
    int aqi = -1;
    std::wstring city;
    std::wstring condition;
};

struct SystemStats {
    float cpuPercent = 0.0f;
    float ramPercent = 0.0f;
    double ramUsedGb = 0.0;
    double ramTotalGb = 0.0;
    double netDownKBps = 0.0;
    double netUpKBps = 0.0;
    int pingMs = -1;
    int batteryPercent = -1;
    bool batteryCharging = false;
    bool onAcPower = true;
    int batteryLifeSec = -1;
    std::vector<float> cpuHistory;
    std::vector<float> netHistory;
    std::vector<BluetoothDeviceBattery> btBatteries;
    std::vector<DevPortEntry> devPorts;
    AiToolStatus ai;
    bool fullscreenAppActive = false;
};

struct ShelfItem {
    std::wstring path;
    std::wstring name;
    bool isImage = false;
    bool isFavorite = false;
    uint64_t sizeBytes = 0;
    std::chrono::steady_clock::time_point addedTime{}; // For shelf cleanup
    int category = 0; // 0=All, 1=Images, 2=Documents, 3=Videos, 4=Audio, 5=Archives, 6=Code
};

struct ClipEntry {
    std::wstring text;
    std::wstring preview;
    std::wstring timestamp;
    bool isUrl = false;
    uint64_t id = 0;
    bool isFavorite = false; // Pinned clips
    int category = 0; // 0=All, 1=Text, 2=URL, 3=Image, 4=FilePath
    bool richText = false; // Rich text formatting
    std::wstring htmlContent; // HTML for rich text
};

struct TodoItem {
    std::wstring text;
    bool done = false;
};

struct TimerState {
    bool running = false;
    bool finished = false;
    bool stopwatch = false;
    double totalSec = 300.0;
    double remainingSec = 300.0;
    double elapsedSec = 0.0;
    std::chrono::steady_clock::time_point lastTick{};
};

struct AppSettings {
    int themeIndex = 0; // 0: Liquid Glass, 1: Solid Black, 2: Candy Glass, 3: Light Glass, 4: Graphite, 5+: Preset themes
    bool dockedNotch = true; // true: Top-Docked Notch with concave ears, false: Floating Island Pill
    bool launchAtLogin = true;
    int fsMode = 0; // 0: Hide in Fullscreen, 1: Slim Telemetry Strip, 2: Always Visible
    bool autoExpandOnHover = false; // false: click to open (hover+scroll adjusts volume cleanly)
    bool compactPill = false; // true: slim 28px collapsed notch
    bool wallpaperSync = true; // sample desktop wallpaper accent when no media is active
    int posMode = 0; // 0: Drag in Browser, 1: Fixed Center, 2: Fixed Right, 3: Top-Left, 4: Bottom-Left, 5: Bottom-Center, 6: Bottom-Right
    int monitorIndex = 0; // 0: primary, >0: display index
    bool showSeconds = false;
    int collapseDelayMs = 450;
    bool shuffleEnabled = false;
    bool repeatEnabled = false;
    float themeIntensity = 0.5f; // Glass blur/transparency intensity 0-1
    int fontIndex = 0; // 0: Segoe UI Variable, 1: Segoe UI, 2: Consolas, 3: JetBrains Mono
    int shelfFilterType = 0; // 0: All, 1: Images, 2: Files

    // Color picker - custom accent color (stored as 0xRRGGBB)
    uint32_t customAccentColor = 0x24CCFA; // Default cyan
    bool useCustomAccent = false;

    // Preset themes (0=Liquid Glass, 1=Solid Black, 2=Candy Glass, 3=Light Glass, 4=Graphite, 5=Cyberpunk, 6=Minimal, 7=Pastel, 8=Neon, 9=Monochrome, 10=Nature)
    int presetTheme = -1; // -1 = none, >=5 = preset theme index

    // Position presets
    int posPreset = 0; // 0=Auto, 1=Top-Center, 2=Top-Right, 3=Top-Left, 4=Bottom-Center, 5=Bottom-Left, 6=Bottom-Right

    // Hover tooltips
    bool showHoverTooltips = true;

    // Press feedback
    bool enablePressFeedback = true;

    // Smooth color transitions
    bool smoothColorTransitions = true;
    float colorTransitionMs = 400.0f;

    // Tab reordering
    std::vector<int> tabOrder; // Custom tab order (indices)

    // Shelf categories
    int shelfCategoryMode = 0; // 0=All, 1=Images, 2=Documents, 3=Videos, 4=Audio, 5=Archives, 6=Code

    // Shelf cleanup
    int shelfCleanupDays = 30; // 0 = disabled

    // Clipboard favorites
    bool clipFavoritesEnabled = true;

    // Clipboard categories
    int clipboardCategoryFilter = 0; // 0=All, 1=Text, 2=URL, 3=Image, 4=FilePath

    // Clipboard templates
    std::vector<std::wstring> clipboardTemplates;

    // QR code customization
    bool qrUseThemeColors = true;
    uint32_t qrDarkColor = 0x000000;
    uint32_t qrLightColor = 0xFFFFFF;

    // Bulk download
    bool enableBulkDownload = true;

    // Rich text clipboard
    bool richTextClipboard = true;

    // Quick actions panel
    std::vector<std::wstring> quickActionCommands;

    // App launcher
    bool enableAppLauncher = true;

    // Memory optimization
    bool lowMemoryMode = false;

    // Island pulses to music
    bool pulseToMusic = true;
    float pulseSensitivity = 1.0f;

    // Volume visualization
    bool volumeVisualization = true;

    // Tab transitions
    int tabTransitionType = 0; // 0=Slide, 1=Fade, 2=Cube, 3=Flip
    float tabTransitionMs = 250.0f;

    // Entrance/exit animations
    bool entranceAnimation = true;
    bool exitAnimation = true;
    float entranceMs = 300.0f;
    float exitMs = 200.0f;

    // Texture caching
    bool textureCaching = true;

    // Redraw on change only
    bool smartRedraw = true;

    // Notifications
    bool enableNotifications = true;
    bool notifAppFilters = true;
    bool quickReplyEnabled = true;
    bool notifGrouping = true;
    bool notifBadge = true;
    bool notifPreview = true;
    bool notifSound = true;
    float notifSoundVolume = 0.5f;

    // Volume slider in collapsed pill
    bool volumeSliderInPill = true;

    // Transparency/acrylic
    bool enableAcrylic = true;
    float acrylicOpacity = 0.85f;

    // Desktop icons
    bool showDesktopIcons = true;

    // Context menu
    bool contextMenuAddToShelf = true;

    // Screenshot
    bool screenshotAddToShelf = true;

    // Cheating-Daddy Stealth & Live Copilot
    bool stealthMode = false;      // WDA_EXCLUDEFROMCAPTURE: invisible in Zoom/Meet/Teams/OBS screen share
    bool clickThrough = false;     // WS_EX_TRANSPARENT: pass mouse clicks straight through overlay
    float stealthOpacity = 0.94f;  // 0.30..1.00 layered window alpha
    int copilotProfile = 0;        // 0=Interview, 1=Coding, 2=System Design, 3=Sales, 4=Meeting, 5=Custom
};
