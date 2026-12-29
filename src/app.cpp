#include "app.hpp"
#include "resource.h"
#include <windowsx.h>
#include <timeapi.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <thread>

static void AppLog(const char* msg, DWORD err = 0) {
    std::ofstream f(WideToUtf8(GetDataDir() + L"\\startup.log"), std::ios::app);
    f << "[app] " << msg << " err=" << err << "\n";
}

namespace {

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_WALLPAPER_ACCENT = WM_APP + 2;
constexpr UINT WM_TOAST_WATCH = WM_APP + 230;
constexpr UINT_PTR TIMER_ANIM = 1;
constexpr UINT_PTR TIMER_IDLE = 2;
constexpr UINT_PTR TIMER_FG = 3;
constexpr UINT_PTR TIMER_AMBIENT = 4;
constexpr int HOTKEY_TOGGLE = 1001;
constexpr int HOTKEY_MIC_MUTE = 1002;
constexpr int HOTKEY_DESKTOP_ICONS = 1004;
constexpr int HOTKEY_VOICE_ASK = 1005;
constexpr int HOTKEY_DICTATE = 1006;
constexpr int HOTKEY_POINT_ASK = 1007;
constexpr int HOTKEY_RED_PEN = 1008;
constexpr int HOTKEY_PANIC_STOP = 1009;
constexpr int HOTKEY_TOGGLE_SHORT = 1010;
constexpr int HOTKEY_DICTATE_SHORT = 1011;
constexpr int HOTKEY_POINT_SHORT = 1012;
constexpr int HOTKEY_RESET_POS = 1013;
constexpr int HOTKEY_STEALTH = 1014;
constexpr int HOTKEY_CLICKTHRU = 1015;
constexpr int HOTKEY_COPILOT_ASK = 1016;
constexpr int HOTKEY_OCR_SNIP = 1017;

constexpr UINT CMD_TRAY_OPEN = 2001;
constexpr UINT CMD_TRAY_THEME = 2002;
constexpr UINT CMD_TRAY_SHAPE = 2003;
constexpr UINT CMD_TRAY_POS = 2004;
constexpr UINT CMD_TRAY_MIC = 2005;
constexpr UINT CMD_TRAY_AUTOSTART = 2006;
constexpr UINT CMD_TRAY_QUIT = 2007;
constexpr UINT CMD_TRAY_RESET_POS = 2008;
constexpr UINT CMD_TRAY_STEALTH = 2009;
constexpr UINT CMD_TRAY_CLICKTHRU = 2010;
constexpr UINT CMD_TRAY_COPILOT = 2011;

bool ExtractJsonStrSimple(const std::string& json, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p = json.find('"', p + 1);
    if (p == std::string::npos) return false;
    size_t e = json.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = json.substr(p + 1, e - (p + 1));
    return true;
}

bool ExtractJsonBoolSimple(const std::string& json, const char* key, bool def) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return def;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    while (p + 1 < json.size() && (json[p + 1] == ' ' || json[p + 1] == '\t')) p++;
    if (json.compare(p + 1, 4, "true") == 0) return true;
    if (json.compare(p + 1, 5, "false") == 0) return false;
    return def;
}

bool ParseHexColIsland(const std::string& hex, D2D1_COLOR_F& out) {
    std::string s = (!hex.empty() && hex[0] == '#') ? hex.substr(1) : hex;
    if (s.size() != 6) return false;
    unsigned v = static_cast<unsigned>(strtoul(s.c_str(), nullptr, 16));
    out = D2D1::ColorF(((v >> 16) & 0xFF) / 255.0f, ((v >> 8) & 0xFF) / 255.0f, (v & 0xFF) / 255.0f, 1.0f);
    return true;
}

std::wstring UrlEncode(const std::wstring& w) {
    std::string u = WideToUtf8(w);
    std::wstring out;
    for (unsigned char c : u) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out += static_cast<wchar_t>(c);
        } else if (c == ' ') {
            out += L"%20";
        } else {
            wchar_t buf[8];
            swprintf_s(buf, L"%%%02X", c);
            out += buf;
        }
    }
    return out;
}

struct MonEnumData {
    std::vector<HMONITOR> list;
};

BOOL CALLBACK EnumMonProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    auto* d = reinterpret_cast<MonEnumData*>(lp);
    d->list.push_back(hm);
    return TRUE;
}

std::wstring ExpandEnvW(const wchar_t* s) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = ExpandEnvironmentStringsW(s, buf, MAX_PATH * 2);
    return (n > 0 && n < MAX_PATH * 2) ? std::wstring(buf) : std::wstring(s);
}

void SetDesktopIconsVisible(bool show) {
    HWND progman = FindWindowW(L"Progman", nullptr);
    HWND defView = progman ? FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr) : nullptr;
    if (!defView) {
        HWND worker = nullptr;
        while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
            defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
            if (defView) break;
        }
    }
    if (defView) {
        if (HWND list = FindWindowExW(defView, nullptr, L"SysListView32", nullptr)) {
            ShowWindow(list, show ? SW_SHOWNA : SW_HIDE);
        } else {
            ShowWindow(defView, show ? SW_SHOWNA : SW_HIDE);
        }
    }
}

} // namespace

FluidicIslandApp::FluidicIslandApp() {
    expandSpring_.Snap(0.0f);
    hideSpring_.Snap(0.0f);
    userWantsVisible_ = false;
    expanded_ = false;
    tuckSpring_.Snap(0.0f);
    hoverSpring_.Snap(0.0f);
    dodgeSpring_.Snap(0.0f);
    collapsedWSpring_.Snap(244.0f);
    collapsedHSpring_.Snap(34.0f);
    tabSlideSpring_.Snap(0.0f);
    tabContentSlide_.Snap(0.0f);
    pressSpring_.Snap(0.0f);
    volumeBarSpring_.Snap(0.5f);
    brightBarSpring_.Snap(75.0f);
    lastFrame_ = std::chrono::steady_clock::now();
}

FluidicIslandApp::~FluidicIslandApp() {
    if (timerPeriodActive_) {
        timeEndPeriod(1);
        timerPeriodActive_ = false;
    }
    if (waveSyncView_) {
        UnmapViewOfFile(waveSyncView_);
        waveSyncView_ = nullptr;
    }
    if (waveSyncMap_) {
        CloseHandle(waveSyncMap_);
        waveSyncMap_ = nullptr;
    }
    mirror_.Stop();
    phoneShare_.Stop();
    if (hwnd_) {
        assistant_.Shutdown();
        overlay_.Shutdown();
        RevokeDragDrop(hwnd_);
        RemoveClipboardFormatListener(hwnd_);
        UnregisterHotKey(hwnd_, HOTKEY_TOGGLE);
        UnregisterHotKey(hwnd_, HOTKEY_MIC_MUTE);
        UnregisterHotKey(hwnd_, HOTKEY_DESKTOP_ICONS);
        UnregisterHotKey(hwnd_, HOTKEY_VOICE_ASK);
        UnregisterHotKey(hwnd_, HOTKEY_DICTATE);
        UnregisterHotKey(hwnd_, HOTKEY_POINT_ASK);
        UnregisterHotKey(hwnd_, HOTKEY_RED_PEN);
        UnregisterHotKey(hwnd_, HOTKEY_PANIC_STOP);
        UnregisterHotKey(hwnd_, HOTKEY_TOGGLE_SHORT);
        UnregisterHotKey(hwnd_, HOTKEY_DICTATE_SHORT);
        UnregisterHotKey(hwnd_, HOTKEY_POINT_SHORT);
        UnregisterHotKey(hwnd_, HOTKEY_RESET_POS);
        UnregisterHotKey(hwnd_, HOTKEY_STEALTH);
        UnregisterHotKey(hwnd_, HOTKEY_CLICKTHRU);
        UnregisterHotKey(hwnd_, HOTKEY_COPILOT_ASK);
        UnregisterHotKey(hwnd_, HOTKEY_OCR_SNIP);
        RemoveTrayIcon();
    }
    toastWatcher_.Stop();
    if (trayIcon_) {
        DestroyIcon(trayIcon_);
        trayIcon_ = nullptr;
    }
    if (dropTarget_) {
        dropTarget_->Release();
        dropTarget_ = nullptr;
    }
    sensors_.Stop();
    media_.Stop();
}

bool FluidicIslandApp::Init(HINSTANCE hInst) {
    hInst_ = hInst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProcStatic;
    wc.hInstance = hInst_;
    wc.lpszClassName = L"FluidicIslandStageWnd";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst_, MAKEINTRESOURCEW(IDI_FLUIDICISLAND), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst_, MAKEINTRESOURCEW(IDI_FLUIDICISLAND), IMAGE_ICON,
                                              GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!wc.hIconSm) wc.hIconSm = wc.hIcon;
    if (!RegisterClassExW(&wc)) { AppLog("RegisterClassExW failed", GetLastError()); return false; }

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"FluidicIsland", WS_POPUP,
        0, 0, IslandRenderer::STAGE_W, IslandRenderer::STAGE_H,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) { AppLog("CreateWindowExW failed", GetLastError()); return false; }

    uia_.Init(hwnd_, L"FluidicIsland", L"FluidicIslandRoot", UIA_PaneControlTypeId, WM_APP + 211);
    msgTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    PositionWindowOnMonitor(store_.GetSettings().monitorIndex);
    if (!renderer_.Init(hwnd_, dpiScale_)) { AppLog("renderer_.Init failed"); return false; }

    AddClipboardFormatListener(hwnd_);
    RegisterHotKey(hwnd_, HOTKEY_TOGGLE, MOD_CONTROL | MOD_ALT, VK_SPACE);
    RegisterHotKey(hwnd_, HOTKEY_MIC_MUTE, MOD_CONTROL | MOD_ALT, 'M');
    RegisterHotKey(hwnd_, HOTKEY_DESKTOP_ICONS, MOD_CONTROL | MOD_ALT, 'I'); // Ctrl+Alt+I to toggle desktop icons
    RegisterHotKey(hwnd_, HOTKEY_VOICE_ASK, MOD_CONTROL | MOD_ALT, 'V');
    RegisterHotKey(hwnd_, HOTKEY_DICTATE, MOD_CONTROL | MOD_ALT, 'D');
    RegisterHotKey(hwnd_, HOTKEY_POINT_ASK, MOD_CONTROL | MOD_ALT, 'P');
    RegisterHotKey(hwnd_, HOTKEY_RED_PEN, MOD_CONTROL | MOD_ALT, 'K');
    RegisterHotKey(hwnd_, HOTKEY_PANIC_STOP, MOD_CONTROL | MOD_SHIFT, VK_SPACE);
    RegisterHotKey(hwnd_, HOTKEY_TOGGLE_SHORT, MOD_ALT, VK_OEM_3); // Alt+` expand/collapse
    RegisterHotKey(hwnd_, HOTKEY_DICTATE_SHORT, MOD_ALT, 'X');     // Alt+X dictate
    RegisterHotKey(hwnd_, HOTKEY_POINT_SHORT, MOD_ALT, 'Q');       // Alt+Q point & lasso
    RegisterHotKey(hwnd_, HOTKEY_RESET_POS, MOD_CONTROL | MOD_ALT, 'R'); // Ctrl+Alt+R reset island position
    RegisterHotKey(hwnd_, HOTKEY_STEALTH, MOD_ALT | MOD_SHIFT, 'S');     // Alt+Shift+S toggle Stealth screen-share hide
    RegisterHotKey(hwnd_, HOTKEY_CLICKTHRU, MOD_ALT | MOD_SHIFT, 'C');   // Alt+Shift+C toggle Click-Through
    RegisterHotKey(hwnd_, HOTKEY_COPILOT_ASK, MOD_ALT | MOD_SHIFT, 'A'); // Alt+Shift+A analyze screen + live transcript
    RegisterHotKey(hwnd_, HOTKEY_OCR_SNIP, MOD_ALT | MOD_SHIFT, 'O');    // Alt+Shift+O offline Windows OCR snip to clipboard

    overlay_.Init(hInst_);
    AssistantCallbacks acb;
    acb.showToast = [this](const std::wstring& msg) { ShowToast(msg); };
    acb.switchTab = [this](int subTab) {
        SwitchTab(IslandTab::AI);
        if (subTab >= 0 && subTab <= 4) aiSubTab_ = subTab;
        SetExpanded(true);
    };
    acb.startTimer = [this](double mins) {
        timer_.running = true;
        timer_.finished = false;
        timer_.stopwatch = false;
        timer_.totalSec = mins * 60.0;
        timer_.remainingSec = timer_.totalSec;
        timer_.lastTick = std::chrono::steady_clock::now();
        EnsureFastTimer();
    };
    acb.toggleMicMute = [this]() { media_.ToggleMicMute(); };
    acb.adjustVolume = [this](float dv) { media_.AdjustMasterVolume(dv); volumeToast_ = 1.6f; };
    acb.setMute = [this](bool mu) { if (media_.GetSnapshot().masterMuted != mu) media_.ToggleMute(); };
    acb.mediaPlayPause = [this]() { media_.PlayPause(); };
    acb.mediaNext = [this]() { media_.Next(); };
    acb.mediaPrev = [this]() { media_.Previous(); };
    acb.adjustBrightness = [this](int dp) { brightnessPct_ = brightness_.Adjust(dp, activeMonitor_); brightnessToast_ = 1.6f; };
    acb.notifyUi = [this](const std::wstring& code) {
        if (code == L"ASK_FIRST") {
            userWantsVisible_ = true;
            EnsureFastTimer();
        }
    };
    acb.getIslandAnchorPx = [this]() -> POINT {
        POINT org{0, 0};
        ClientToScreen(hwnd_, &org);
        D2D1_RECT_F b = renderer_.GetCurrentBounds();
        return POINT{
            org.x + static_cast<LONG>(((b.left + b.right) * 0.5f) * dpiScale_),
            org.y + static_cast<LONG>(b.bottom * dpiScale_)
        };
    };
    assistant_.Init(hwnd_, &vault_, &overlay_, std::move(acb));
    std::thread([this]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        vault_.Load();
        // Let logon settle cleanly before crawling user folders
        for (int i = 0; i < 15 && hwnd_ && IsWindow(hwnd_); ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (hwnd_ && IsWindow(hwnd_)) {
            vault_.ReindexFolders();
            PostMessageW(hwnd_, WM_APP + 220, 0, 0);
        }
    }).detach();

    // Sample wallpaper accent synchronously after window creation for immediate theme colors
    if (SampleWallpaperAccent(wallpaperAccent_)) {
        hasWallpaperAccent_ = true;
    }

    dropTarget_ = new ShelfDropTarget(
        [this](bool entering) {
            dragHover_ = entering ? 1.0f : 0.0f;
            if (entering && !expanded_) {
                SwitchTab(IslandTab::Shelf);
                SetExpanded(true);
            }
            EnsureFastTimer();
        },
        [this](const std::vector<std::wstring>& files) {
            store_.AddShelfFiles(files);
            SwitchTab(IslandTab::Shelf);
            SetExpanded(true);
            ShowToast(L"Added to Shelf");
        }
    );
    RegisterDragDrop(hwnd_, dropTarget_);

    InitTrayIcon();
    media_.Start();
    sensors_.Start(hwnd_);
    toastWatcher_.SetEnabled(store_.GetSettings().enableNotifications);
    toastWatcher_.Start(hwnd_, WM_TOAST_WATCH);
    assistant_.SetCopilotProfile(store_.GetSettings().copilotProfile);
    ApplyStealthAndWindowFlags();
    RefreshUserThemeAndPlugins();
    // Defer the first weather refresh to the idle timer so network lookups
    // (geolocation + forecast) don't block startup right after boot.
    RefreshWallpaperAccentAsync();
    RefreshFluidicWallTheme();

    SyncAutostartRegistry(store_.GetSettings().launchAtLogin);

    // Register context menu if enabled
    if (store_.GetSettings().contextMenuAddToShelf) {
        RegisterContextMenu();
    }

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetTimer(hwnd_, TIMER_IDLE, 1000, nullptr);
    SetTimer(hwnd_, TIMER_FG, 35, nullptr);
    EnsureFastTimer();

    {
        char msg[256];
        snprintf(msg, sizeof(msg), "Init done: pos=(%d,%d) size=(%d,%d) dpi=%.2f monitorX=(%d-%d)",
                 currentWinX_, baseY_, physW_, static_cast<int>(IslandRenderer::STAGE_H * dpiScale_), dpiScale_, monLeft_, monRight_);
        AppLog(msg);
    }
    Tick();
    return true;
}

void FluidicIslandApp::EnsureFastTimer() {
    if (!hwnd_) return;
    fastTimerActive_ = true;
}

void FluidicIslandApp::ApplyStealthAndWindowFlags() {
    auto s = store_.GetSettings();
    if (hwnd_ && IsWindow(hwnd_)) {
        SetWindowDisplayAffinity(hwnd_, s.stealthMode ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
        LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        if (s.clickThrough) ex |= WS_EX_TRANSPARENT;
        else ex &= ~WS_EX_TRANSPARENT;
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
    }
    if (overlay_.GetHwnd() && IsWindow(overlay_.GetHwnd())) {
        SetWindowDisplayAffinity(overlay_.GetHwnd(), s.stealthMode ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    }
}

void FluidicIslandApp::RefreshUserThemeAndPlugins() {
    auto now = std::chrono::steady_clock::now();
    if (userTheme_.lastCheck.time_since_epoch().count() != 0 &&
        now - userTheme_.lastCheck < std::chrono::milliseconds(2000)) {
        return;
    }
    userTheme_.lastCheck = now;
    std::wstring dataDir = GetDataDir();
    std::wstring themePath = dataDir + L"\\theme.json";
    if (GetFileAttributesW(themePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream out(WideToUtf8(themePath), std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out << "{\n  \"enabled\": false,\n  \"accent\": \"#24CCFA\"\n}\n";
        }
    }
    std::wstring plugDir = dataDir + L"\\plugins";
    CreateDirectoryW(plugDir.c_str(), nullptr);
    std::wstring samplePlug = plugDir + L"\\sample_action.json";
    if (GetFileAttributesW(samplePlug.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream out(WideToUtf8(samplePlug), std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out << "{\n  \"enabled\": false,\n  \"id\": \"open_github\",\n  \"title\": \"GitHub\",\n  \"command\": \"https://github.com\",\n  \"args\": \"\"\n}\n";
        }
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(themePath.c_str(), GetFileExInfoStandard, &fad)) {
        if (fad.ftLastWriteTime.dwLowDateTime != userTheme_.themeMtime.dwLowDateTime ||
            fad.ftLastWriteTime.dwHighDateTime != userTheme_.themeMtime.dwHighDateTime) {
            userTheme_.themeMtime = fad.ftLastWriteTime;
            std::ifstream in(WideToUtf8(themePath), std::ios::binary);
            if (in.is_open()) {
                std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                userTheme_.enabled = ExtractJsonBoolSimple(raw, "enabled", false);
                std::string acc;
                userTheme_.hasAccent = ExtractJsonStrSimple(raw, "accent", acc) && ParseHexColIsland(acc, userTheme_.accent);
            }
        }
    }

    userPlugins_.clear();
    WIN32_FIND_DATAW pfd{};
    HANDLE ph = FindFirstFileW((plugDir + L"\\*.json").c_str(), &pfd);
    if (ph != INVALID_HANDLE_VALUE) {
        do {
            if (pfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::ifstream pin(WideToUtf8(plugDir + L"\\" + pfd.cFileName), std::ios::binary);
            if (!pin.is_open()) continue;
            std::string raw((std::istreambuf_iterator<char>(pin)), std::istreambuf_iterator<char>());
            if (!ExtractJsonBoolSimple(raw, "enabled", false)) continue;
            RenderModel::IslandPluginEntry e;
            std::string id, title, cmd, args;
            ExtractJsonStrSimple(raw, "id", id);
            ExtractJsonStrSimple(raw, "title", title);
            ExtractJsonStrSimple(raw, "command", cmd);
            ExtractJsonStrSimple(raw, "args", args);
            if (title.empty() || cmd.empty()) continue;
            e.id = Utf8ToWide(id.empty() ? title : id);
            e.title = Utf8ToWide(title);
            e.cmd = Utf8ToWide(cmd);
            e.args = Utf8ToWide(args);
            userPlugins_.push_back(std::move(e));
            if (userPlugins_.size() >= 6) break;
        } while (FindNextFileW(ph, &pfd));
        FindClose(ph);
    }
}

void FluidicIslandApp::RefreshWallpaperAccentAsync() {
    HWND target = hwnd_;
    QueueUserWorkItem([](LPVOID p) -> DWORD {
        HWND wnd = static_cast<HWND>(p);
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        D2D1_COLOR_F col{};
        if (SampleWallpaperAccent(col)) {
            uint8_t r = static_cast<uint8_t>(std::clamp(col.r * 255.0f, 0.0f, 255.0f));
            uint8_t g = static_cast<uint8_t>(std::clamp(col.g * 255.0f, 0.0f, 255.0f));
            uint8_t b = static_cast<uint8_t>(std::clamp(col.b * 255.0f, 0.0f, 255.0f));
            WPARAM packed = (static_cast<WPARAM>(r) << 16) | (static_cast<WPARAM>(g) << 8) | static_cast<WPARAM>(b);
            PostMessageW(wnd, WM_WALLPAPER_ACCENT, packed, 1);
        }
        CoUninitialize();
        return 0;
    }, target, WT_EXECUTEDEFAULT);
}

void FluidicIslandApp::PositionWindowOnMonitor(int monitorIdx) {
    MonEnumData med;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonProc, reinterpret_cast<LPARAM>(&med));
    monitorCount_ = std::max(1, static_cast<int>(med.list.size()));

    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!med.list.empty()) {
        int idx = std::clamp(monitorIdx, 0, static_cast<int>(med.list.size()) - 1);
        if (monitorIdx == 0) {
            // Put primary monitor first when index == 0
            HMONITOR pri = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
            mon = pri;
        } else {
            mon = med.list[idx];
        }
    }
    activeMonitor_ = mon;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi) / 96.0f);

    int physW = static_cast<int>(IslandRenderer::STAGE_W * dpiScale_);
    int physH = static_cast<int>(IslandRenderer::STAGE_H * dpiScale_);
    monLeft_ = mi.rcMonitor.left;
    monRight_ = mi.rcMonitor.right;
    physW_ = physW;
    baseX_ = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - physW) / 2;
    baseY_ = mi.rcMonitor.top;
    baseBotY_ = mi.rcWork.bottom - physH;

    float monDipW = static_cast<float>(mi.rcMonitor.right - mi.rcMonitor.left) / dpiScale_;
    float centerDip = monDipW * 0.5f;
    float rightTargetCenterDip = std::max(centerDip, monDipW - 352.0f);
    maxDodgeDip_ = std::max(0.0f, rightTargetCenterDip - centerDip);

    float initDodge = ComputeTargetDodgeDip();
    dodgeSpring_.Snap(initDodge);
    currentWinX_ = std::clamp(baseX_ + static_cast<int>(std::round(initDodge * dpiScale_)),
                              monLeft_, std::max(monLeft_, monRight_ - physW_));
    currentWinY_ = (store_.GetSettings().posMode >= 4) ? baseBotY_ : baseY_;
    SetWindowPos(hwnd_, HWND_TOPMOST, currentWinX_, currentWinY_, physW, physH, SWP_NOACTIVATE | SWP_NOZORDER);
}

bool FluidicIslandApp::CheckBrowserDodgeActive() {
    HWND fg = GetForegroundWindow();
    auto now = std::chrono::steady_clock::now();
    if (fg == lastFgHwnd_ &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFgCheck_).count() < 180) {
        return lastFgBrowserMax_;
    }
    lastFgHwnd_ = fg;
    lastFgCheck_ = now;
    lastFgBrowserMax_ = false;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(activeMonitor_, &mi)) return false;
    LONG centerX = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;

    static const wchar_t* kSkipOverlays[] = {
        L"screenclippinghost.exe", L"snippingtool.exe", L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe", L"searchhost.exe", L"searchapp.exe",
        L"textinputhost.exe", L"lockapp.exe", L"fluidicisland.exe"
    };
    static const wchar_t* kBrowsers[] = {
        L"brave.exe", L"chrome.exe", L"msedge.exe", L"firefox.exe",
        L"opera.exe", L"vivaldi.exe", L"arc.exe", L"zen.exe",
        L"waterfox.exe", L"floorp.exe", L"thorium.exe"
    };

    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (w == hwnd_ || !IsWindowVisible(w) || IsIconic(w)) continue;

        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;

        if (MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) != activeMonitor_) continue;

        RECT wr{};
        if (!GetWindowRect(w, &wr)) continue;
        if ((wr.right - wr.left) < 160 || (wr.bottom - wr.top) < 100) continue;

        // Only inspect windows covering the top-center strip where FluidicIsland docks
        if (wr.top > mi.rcWork.top + 14 || wr.bottom < mi.rcWork.top + 80 ||
            wr.right < centerX - 140 || wr.left > centerX + 140) {
            continue;
        }

        wchar_t cls[64]{};
        GetClassNameW(w, cls, 64);
        if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            continue;
        }

        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid <= 4) continue;
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProc) continue;
        wchar_t exe[MAX_PATH]{};
        DWORD len = MAX_PATH;
        bool ok = (QueryFullProcessImageNameW(hProc, 0, exe, &len) != FALSE);
        CloseHandle(hProc);
        if (!ok) continue;

        std::wstring path = exe;
        auto slash = path.find_last_of(L"\\/");
        std::wstring name = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
        for (auto& c : name) c = towlower(c);

        bool isTransientOverlay = false;
        for (const auto* ov : kSkipOverlays) {
            if (name == ov) { isTransientOverlay = true; break; }
        }
        if (isTransientOverlay) continue;

        // First real app window covering top-center determines whether a browser is on top
        bool maximizedOrTopWide = IsZoomed(w) ||
            (wr.top <= mi.rcWork.top + 10 && (wr.right - wr.left) >= (mi.rcWork.right - mi.rcWork.left) - 48);
        if (!maximizedOrTopWide) return false;

        for (const auto* b : kBrowsers) {
            if (name == b) {
                lastFgBrowserMax_ = true;
                return true;
            }
        }
        return false;
    }
    return false;
}

float FluidicIslandApp::ComputeTargetDodgeDip() {
    auto s = store_.GetSettings();
    float base = 0.0f;
    if (s.posMode == 2 || s.posMode == 6) base = maxDodgeDip_;
    else if (s.posMode == 3 || s.posMode == 4) base = -maxDodgeDip_;
    float monDipW = static_cast<float>(monRight_ - monLeft_) / dpiScale_;
    float halfW = std::max(110.0f, collapsedWSpring_.val * 0.5f);
    float maxTravel = std::max(0.0f, monDipW * 0.5f - halfW - 10.0f);
    return std::clamp(base + browserOffsetDip_, -maxTravel, maxTravel);
}

void FluidicIslandApp::ResetIslandPosition() {
    if (std::fabs(browserOffsetDip_) < 0.5f) {
        ShowToast(L"Already at Default Position");
        EnsureFastTimer();
        Tick();
        return;
    }
    browserOffsetDip_ = 0.0f;
    draggingIsland_ = false;
    islandDragMoved_ = false;
    ShowToast(L"Position Reset");
    EnsureFastTimer();
    Tick();
}

void FluidicIslandApp::SetExpanded(bool expand) {
    if (expand) {
        userWantsVisible_ = true; // manual intent always overrides auto-hide when showing
    } else {
        userWantsVisible_ = false; // user manually closed: allow auto-hide again
    }
    if (expanded_ == expand) return;
    if (!expand && editMode_ != 0) ExitEditMode(true);
    if (!expand && mirrorActive_) {
        mirror_.Stop();
        mirrorActive_ = false;
    }
    expanded_ = expand;
    expandSpring_.target = expand ? 1.0f : 0.0f;
    BOOL animOn = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animOn, 0);
    if (!animOn) expandSpring_.Snap(expand ? 1.0f : 0.0f);
    EnsureFastTimer();
}

void FluidicIslandApp::SwitchTab(IslandTab tab) {
    if (activeTab_ == tab) return;
    int oldIdx = static_cast<int>(activeTab_);
    int newIdx = static_cast<int>(tab);
    if (editMode_ != 0) ExitEditMode(true);
    if (mirrorActive_ && tab != IslandTab::Now) {
        mirror_.Stop();
        mirrorActive_ = false;
    }
    activeTab_ = tab;
    BOOL animOn = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animOn, 0);
    if (animOn) {
        tabFadeAlpha_ = 0.05f;
        tabSlideSpring_.target = static_cast<float>(newIdx);
        tabContentSlide_.Snap((newIdx > oldIdx) ? 20.0f : -20.0f);
        tabContentSlide_.target = 0.0f;
    } else {
        tabFadeAlpha_ = 1.0f;
        tabSlideSpring_.Snap(static_cast<float>(newIdx));
        tabContentSlide_.Snap(0.0f);
    }
    EnsureFastTimer();
}

void FluidicIslandApp::EnterEditMode(int mode) {
    editMode_ = mode;
    editBuffer_ = (mode == 2) ? store_.GetQuickNote() : L"";
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_NOACTIVATE);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    EnsureFastTimer();
}

void FluidicIslandApp::ExitEditMode(bool commit) {
    if (editMode_ == 0) return;
    if (commit) {
        if (editMode_ == 1 && !editBuffer_.empty()) {
            store_.AddTodo(editBuffer_);
            ShowToast(L"Task added");
        } else if (editMode_ == 2) {
            store_.SetQuickNote(editBuffer_);
            ShowToast(L"Note saved");
        } else if (editMode_ == 3 && !editBuffer_.empty()) {
            assistant_.SubmitAsk(editBuffer_);
        }
    }
    editMode_ = 0;
    editBuffer_.clear();
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
}

void FluidicIslandApp::ShowToast(const std::wstring& msg) {
    statusToast_ = msg;
    statusToastAlpha_ = 1.0f;
    EnsureFastTimer();
}

void FluidicIslandApp::ShowNotify(const std::wstring& msg) {
    if (!store_.GetSettings().enableNotifications) return;
    ShowToast(msg);
}

void FluidicIslandApp::SyncAutostartRegistry(bool enable, bool force) {
    bool legacyRemoved = false;
    HKEY hkRun = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hkRun) == ERROR_SUCCESS) {
        if (RegQueryValueExW(hkRun, L"FluidicIsland", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            RegDeleteValueW(hkRun, L"FluidicIsland");
            legacyRemoved = true;
        }
        RegCloseKey(hkRun);
    }

    if (enable) {
        HKEY hkSer = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Serialize",
                            0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkSer, nullptr) == ERROR_SUCCESS) {
            DWORD zero = 0;
            RegSetValueExW(hkSer, L"StartupDelayInMSec", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
            RegSetValueExW(hkSer, L"WaitForIdleState", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
            RegCloseKey(hkSer);
        }
    }

    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring exeStr(exePath);

    std::wstring existingMarker;
    {
        HKEY hkState = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FluidicIsland", 0, KEY_QUERY_VALUE, &hkState) == ERROR_SUCCESS) {
            wchar_t buf[MAX_PATH * 2] = {};
            DWORD cb = sizeof(buf);
            if (RegQueryValueExW(hkState, L"TaskAutostartCmd", nullptr, nullptr,
                                 reinterpret_cast<LPBYTE>(buf), &cb) == ERROR_SUCCESS) {
                existingMarker = buf;
            }
            RegCloseKey(hkState);
        }
    }

    if (!force && !legacyRemoved && enable && existingMarker == exeStr) {
        return;
    }

    struct AutostartJob {
        bool enable;
        std::wstring exe;
    };
    auto* job = new AutostartJob{enable, exeStr};
    QueueUserWorkItem([](LPVOID p) -> DWORD {
        std::unique_ptr<AutostartJob> j(static_cast<AutostartJob*>(p));
        auto xmlEscape = [](const std::wstring& s) {
            std::wstring out;
            out.reserve(s.size() + 8);
            for (wchar_t c : s) {
                if (c == L'&') out += L"&amp;";
                else if (c == L'<') out += L"&lt;";
                else if (c == L'>') out += L"&gt;";
                else if (c == L'"') out += L"&quot;";
                else if (c == L'\'') out += L"&apos;";
                else out += c;
            }
            return out;
        };
        auto runHidden = [](std::wstring cmdLine) -> DWORD {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                                CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                return 1;
            }
            WaitForSingleObject(pi.hProcess, 8000);
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return code;
        };

        if (j->enable) {
            wchar_t dom[256] = {}, usr[256] = {}, tmpDir[MAX_PATH] = {};
            DWORD nd = GetEnvironmentVariableW(L"USERDOMAIN", dom, 256);
            DWORD nu = GetEnvironmentVariableW(L"USERNAME", usr, 256);
            std::wstring userId = (nd > 0 && nu > 0) ? (std::wstring(dom, nd) + L"\\" + std::wstring(usr, nu))
                                                     : std::wstring(usr, nu);
            if (!GetTempPathW(MAX_PATH, tmpDir)) wcscpy_s(tmpDir, L".\\");
            std::wstring xmlPath = std::wstring(tmpDir) + L"FluidicIsland_autostart.xml";

            std::wstring escUser = xmlEscape(userId);
            std::wstring escExe = xmlEscape(j->exe);
            std::wstring xml =
                L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
                L"<Task version=\"1.3\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
                L"  <RegistrationInfo><Description>Launch FluidicIsland at Windows sign-in</Description></RegistrationInfo>\r\n"
                L"  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + escUser + L"</UserId></LogonTrigger></Triggers>\r\n"
                L"  <Principals><Principal id=\"Author\"><UserId>" + escUser + L"</UserId>"
                L"<LogonType>InteractiveToken</LogonType><RunLevel>LeastPrivilege</RunLevel></Principal></Principals>\r\n"
                L"  <Settings>\r\n"
                L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
                L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
                L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
                L"    <AllowHardTerminate>false</AllowHardTerminate>\r\n"
                L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
                L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
                L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
                L"    <Enabled>true</Enabled>\r\n"
                L"    <Hidden>false</Hidden>\r\n"
                L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
                L"    <Priority>4</Priority>\r\n"
                L"  </Settings>\r\n"
                L"  <Actions Context=\"Author\"><Exec><Command>" + escExe + L"</Command></Exec></Actions>\r\n"
                L"</Task>\r\n";

            HANDLE hf = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                uint16_t bom = 0xFEFF;
                WriteFile(hf, &bom, sizeof(bom), &wr, nullptr);
                WriteFile(hf, xml.data(), static_cast<DWORD>(xml.size() * sizeof(wchar_t)), &wr, nullptr);
                CloseHandle(hf);
                DWORD rc = runHidden(L"schtasks.exe /Create /TN \"FluidicIsland\" /XML \"" + xmlPath + L"\" /F");
                DeleteFileW(xmlPath.c_str());
                if (rc == 0) {
                    HKEY hkState = nullptr;
                    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FluidicIsland", 0, nullptr, 0,
                                        KEY_SET_VALUE, nullptr, &hkState, nullptr) == ERROR_SUCCESS) {
                        RegSetValueExW(hkState, L"TaskAutostartCmd", 0, REG_SZ,
                                       reinterpret_cast<const BYTE*>(j->exe.c_str()),
                                       static_cast<DWORD>((j->exe.size() + 1) * sizeof(wchar_t)));
                        RegCloseKey(hkState);
                    }
                }
            }
        } else {
            runHidden(L"schtasks.exe /Delete /TN \"FluidicIsland\" /F");
            HKEY hkState = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FluidicIsland", 0, KEY_SET_VALUE, &hkState) == ERROR_SUCCESS) {
                RegDeleteValueW(hkState, L"TaskAutostartCmd");
                RegCloseKey(hkState);
            }
        }
        return 0;
    }, job, WT_EXECUTEDEFAULT);
}

void FluidicIslandApp::InitTrayIcon() {
    int smW = GetSystemMetrics(SM_CXSMICON);
    int smH = GetSystemMetrics(SM_CYSMICON);
    if (hwnd_) {
        UINT dpi = GetDpiForWindow(hwnd_);
        smW = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        smH = GetSystemMetricsForDpi(SM_CYSMICON, dpi);
    }
    trayIcon_ = static_cast<HICON>(LoadImageW(hInst_, MAKEINTRESOURCEW(IDI_FLUIDICISLAND), IMAGE_ICON, smW, smH, LR_DEFAULTCOLOR));
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid_.uCallbackMessage = WM_TRAYICON;
    nid_.hIcon = trayIcon_ ? trayIcon_ : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid_.szTip, L"FluidicIsland (Click notch to open, Scroll for volume)");
    trayAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE);
}

void FluidicIslandApp::RemoveTrayIcon() {
    if (trayAdded_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        trayAdded_ = false;
    }
}

void FluidicIslandApp::ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, CMD_TRAY_OPEN, expanded_ ? L"Collapse Island" : L"Open Island (Ctrl+Alt+Space)");
    auto s = store_.GetSettings();
    static const wchar_t* kThemeNames[] = {L"Liquid Glass", L"Solid Black", L"Candy Glass", L"Light Glass", L"Graphite", L"Cyberpunk", L"Minimal", L"Pastel", L"Neon", L"Monochrome", L"Nature"};
    static const wchar_t* kPosNames[] = {L"Browser Drag", L"Center", L"Right", L"T-Left", L"B-Left", L"B-Cntr", L"B-Rght"};
    std::wstring themeLbl = std::wstring(L"Cycle Theme (") + kThemeNames[std::clamp(s.themeIndex, 0, 10)] + L")";
    std::wstring posLbl = std::wstring(L"Position: ") + kPosNames[std::clamp(s.posMode, 0, 6)];
    AppendMenuW(menu, MF_STRING, CMD_TRAY_THEME, themeLbl.c_str());
    AppendMenuW(menu, MF_STRING | (s.dockedNotch ? MF_CHECKED : 0), CMD_TRAY_SHAPE, L"Top-Docked Notch (uncheck for Floating Pill)");
    AppendMenuW(menu, MF_STRING, CMD_TRAY_POS, posLbl.c_str());
    if (std::fabs(browserOffsetDip_) > 1.0f) {
        AppendMenuW(menu, MF_STRING, CMD_TRAY_RESET_POS, L"Reset Island Position (Ctrl+Alt+R)");
    }
    AppendMenuW(menu, MF_STRING | (s.stealthMode ? MF_CHECKED : 0), CMD_TRAY_STEALTH, L"Stealth Overlay (Hidden in Share) [Alt+Shift+S]");
    AppendMenuW(menu, MF_STRING | (s.clickThrough ? MF_CHECKED : 0), CMD_TRAY_CLICKTHRU, L"Click-Through Mode [Alt+Shift+C]");
    AppendMenuW(menu, MF_STRING, CMD_TRAY_COPILOT, L"Live Meeting Copilot [Alt+Shift+A]");
    AppendMenuW(menu, MF_STRING, CMD_TRAY_MIC, L"Toggle Mic Mute (Ctrl+Alt+M)");
    AppendMenuW(menu, MF_STRING | (s.launchAtLogin ? MF_CHECKED : 0), CMD_TRAY_AUTOSTART, L"Launch at Windows Sign-in");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_TRAY_QUIT, L"Exit FluidicIsland");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
}

// Context menu integration for "Add to Shelf"
void FluidicIslandApp::RegisterContextMenu() {
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\FluidicIslandAddToShelf",
                        0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        const wchar_t kVerb[] = L"Add to FluidicIsland Shelf";
        RegSetValueExW(hk, L"MUIVerb", 0, REG_SZ, reinterpret_cast<const BYTE*>(kVerb), sizeof(kVerb));
        std::wstring icon = std::wstring(exePath) + L",0";
        RegSetValueExW(hk, L"Icon", 0, REG_SZ, reinterpret_cast<const BYTE*>(icon.c_str()),
                       static_cast<DWORD>((icon.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hk);
    }
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\FluidicIslandAddToShelf\\command",
                        0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        std::wstring cmd = std::wstring(L"\"") + exePath + L"\" --add-to-shelf \"%1\"";
        RegSetValueExW(hk, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hk);
    }
}

void FluidicIslandApp::UnregisterContextMenu() {
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\FluidicIslandAddToShelf");
}

void FluidicIslandApp::AddShelfFile(const std::wstring& file) {
    store_.AddShelfFiles({file});
    ShowToast(L"Added to Shelf: " + std::filesystem::path(file).filename().wstring());
}

int FluidicIslandApp::Run() {
    MSG msg{};
    for (;;) {
        if (!fastTimerActive_) {
            BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
            if (gm <= 0) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) return static_cast<int>(msg.wParam);
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!fastTimerActive_) continue;
            Tick();
            auto t0 = std::chrono::steady_clock::now();
            HRESULT hr = DwmFlush();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (FAILED(hr) || ms < 4) Sleep(16);
        }
    }
    return static_cast<int>(msg.wParam);
}

void FluidicIslandApp::RefreshFluidicWallTheme() {
    // 0. Prefer shared-memory telemetry written every frame by FluidicWall (zero disk I/O + synced FFT waves)
    if (!waveSyncView_) {
        if (!waveSyncMap_) {
            waveSyncMap_ = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\FluidicWallWaveSync_v1");
        }
        if (waveSyncMap_) {
            waveSyncView_ = MapViewOfFile(waveSyncMap_, FILE_MAP_READ, 0, 0, 256);
        }
    }
    if (waveSyncView_) {
        struct SyncPkt {
            uint32_t magic;
            uint32_t version;
            uint64_t tickMs;
            int32_t  style;
            uint32_t primRgb;
            uint32_t secRgb;
            float    audioBlend;
            float    beatEnergy;
            float    spectrum[6];
            uint8_t  playing;
            uint8_t  liquidGlass;
            uint8_t  pad[2];
        };
        SyncPkt pkt{};
        memcpy(&pkt, waveSyncView_, sizeof(pkt));
        ULONGLONG nowMs = GetTickCount64();
        if (pkt.magic == 0x53565746u && pkt.version == 1 && nowMs >= pkt.tickMs && (nowMs - pkt.tickMs) < 1200) {
            hasFluidicWallTheme_ = true;
            pulseWallStyle_ = std::clamp(static_cast<int>(pkt.style), 0, 12);
            pulseWallPrim_ = D2D1::ColorF(((pkt.primRgb >> 16) & 0xFF) / 255.0f, ((pkt.primRgb >> 8) & 0xFF) / 255.0f, (pkt.primRgb & 0xFF) / 255.0f, 1.0f);
            pulseWallSec_ = D2D1::ColorF(((pkt.secRgb >> 16) & 0xFF) / 255.0f, ((pkt.secRgb >> 8) & 0xFF) / 255.0f, (pkt.secRgb & 0xFF) / 255.0f, 1.0f);
            liveThemeSynced_ = true;
            liveThemePlaying_ = (pkt.playing != 0);
            liveThemeLiquidGlass_ = (pkt.liquidGlass != 0);
            hasSyncedWaveTelemetry_ = true;
            syncedAudioBlend_ = std::clamp(pkt.audioBlend, 0.0f, 1.0f);
            syncedBeat_ = std::clamp(pkt.beatEnergy, 0.0f, 1.0f);
            for (int i = 0; i < 6; i++) syncedSpectrum_[i] = std::clamp(pkt.spectrum[i], 0.0f, 1.0f);
            return;
        }
    }
    hasSyncedWaveTelemetry_ = false;
    liveThemeLiquidGlass_ = false;

    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastPwCheck_).count() < 120 && hasFluidicWallTheme_) {
        return;
    }
    lastPwCheck_ = now;

    // 1. Prefer live_theme.dat while FluidicWall is running so taskbar and island always match 1:1
    HWND pwWnd = FindWindowW(L"FluidicWallDockWnd", nullptr);
    if (pwWnd) {
        std::wstring livePath = ExpandEnvW(L"%LOCALAPPDATA%\\FluidicWall\\live_theme.dat");
        WIN32_FILE_ATTRIBUTE_DATA lfad{};
        if (GetFileAttributesExW(livePath.c_str(), GetFileExInfoStandard, &lfad)) {
            if (liveThemeSynced_ &&
                lfad.ftLastWriteTime.dwLowDateTime == lastLiveThemeMtime_.dwLowDateTime &&
                lfad.ftLastWriteTime.dwHighDateTime == lastLiveThemeMtime_.dwHighDateTime) {
                return;
            }
            lastLiveThemeMtime_ = lfad.ftLastWriteTime;
            std::ifstream lin(WideToUtf8(livePath), std::ios::binary);
            if (lin.is_open()) {
                std::string lline;
                int lStyle = -1, lPlay = 0;
                uint32_t pHex = 0, sHex = 0;
                bool hasP = false, hasS = false;
                while (std::getline(lin, lline)) {
                    if (!lline.empty() && lline.back() == '\r') lline.pop_back();
                    if (lline.rfind("style=", 0) == 0) lStyle = std::clamp(atoi(lline.c_str() + 6), 0, 12);
                    else if (lline.rfind("playing=", 0) == 0) lPlay = atoi(lline.c_str() + 8);
                    else if (lline.rfind("prim=", 0) == 0) { pHex = static_cast<uint32_t>(strtoul(lline.c_str() + 5, nullptr, 16)); hasP = true; }
                    else if (lline.rfind("sec=", 0) == 0) { sHex = static_cast<uint32_t>(strtoul(lline.c_str() + 4, nullptr, 16)); hasS = true; }
                }
                if (lStyle >= 0 && hasP && hasS) {
                    hasFluidicWallTheme_ = true;
                    pulseWallStyle_ = lStyle;
                    pulseWallPrim_ = D2D1::ColorF(((pHex >> 16) & 0xFF) / 255.0f, ((pHex >> 8) & 0xFF) / 255.0f, (pHex & 0xFF) / 255.0f, 1.0f);
                    pulseWallSec_ = D2D1::ColorF(((sHex >> 16) & 0xFF) / 255.0f, ((sHex >> 8) & 0xFF) / 255.0f, (sHex & 0xFF) / 255.0f, 1.0f);
                    liveThemeSynced_ = true;
                    liveThemePlaying_ = (lPlay != 0);
                    liveThemeLiquidGlass_ = (lStyle == 0 || lStyle == 4 || lStyle == 7 || lStyle == 8 || lStyle == 9 || lStyle == 11 || lStyle == 12);
                    return;
                }
            }
        }
    }
    liveThemeSynced_ = false;
    liveThemePlaying_ = false;

    std::wstring cfgPath = ExpandEnvW(L"%LOCALAPPDATA%\\FluidicWall\\config.dat");
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(cfgPath.c_str(), GetFileExInfoStandard, &fad)) {
        hasFluidicWallTheme_ = false;
        pulseWallStyle_ = -1;
        return;
    }
    if (hasFluidicWallTheme_ &&
        fad.ftLastWriteTime.dwLowDateTime == lastPwMtime_.dwLowDateTime &&
        fad.ftLastWriteTime.dwHighDateTime == lastPwMtime_.dwHighDateTime) {
        return;
    }
    lastPwMtime_ = fad.ftLastWriteTime;
    std::ifstream in(WideToUtf8(cfgPath), std::ios::binary);
    if (!in.is_open()) return;
    std::string line;
    int style = -1, kind = 0, shader = 0;
    std::wstring media;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("tbStyle=", 0) == 0) style = std::clamp(atoi(line.c_str() + 8), 0, 12);
        else if (line.rfind("kind=", 0) == 0) kind = std::clamp(atoi(line.c_str() + 5), 0, 2);
        else if (line.rfind("shader=", 0) == 0) shader = std::clamp(atoi(line.c_str() + 7), 0, 7);
        else if (line.rfind("media=", 0) == 0) media = Utf8ToWide(line.substr(6));
    }
    if (style >= 0) {
        hasFluidicWallTheme_ = true;
        pulseWallStyle_ = style;
        D2D1_COLOR_F p1 = pulseWallPrim_, p2 = pulseWallSec_;
        if (SampleFluidicWallPalette(kind, shader, media, p1, p2)) {
            pulseWallPrim_ = p1;
            pulseWallSec_ = p2;
        }
    }
}

static void DescribeHitZone(const HitZone& hz, bool expanded, std::wstring& outName, std::wstring& outAutoId) {
    switch (hz.action) {
        case HitAction::SelectTab: {
            static constexpr const wchar_t* kTabs[] = {L"Now", L"Media", L"System", L"Shelf", L"Clipboard", L"Timers", L"Notes", L"AI"};
            int idx = (hz.payload >= 0 && hz.payload < 8) ? hz.payload : 0;
            outName = std::wstring(kTabs[idx]) + L" Tab";
            outAutoId = L"Tab_" + std::to_wstring(idx);
            return;
        }
        case HitAction::ToggleExpand: outName = expanded ? L"Collapse Island" : L"Expand Island"; outAutoId = L"ToggleExpand"; return;
        case HitAction::MediaPrev: outName = L"Previous Track"; outAutoId = L"MediaPrev"; return;
        case HitAction::MediaPlayPause: outName = L"Play or Pause"; outAutoId = L"MediaPlayPause"; return;
        case HitAction::MediaNext: outName = L"Next Track"; outAutoId = L"MediaNext"; return;
        case HitAction::MediaMute: outName = L"Mute Volume"; outAutoId = L"MediaMute"; return;
        case HitAction::MediaSeek: outName = L"Seek Track"; outAutoId = L"MediaSeek"; return;
        case HitAction::VolumeBar: outName = L"Volume Slider"; outAutoId = L"VolumeBar"; return;
        case HitAction::MicToggle: outName = L"Toggle Microphone"; outAutoId = L"MicToggle"; return;
        case HitAction::CycleOutput: outName = L"Switch Audio Output"; outAutoId = L"CycleOutput"; return;
        case HitAction::ToggleLyrics: outName = L"Toggle Lyrics"; outAutoId = L"ToggleLyrics"; return;
        case HitAction::ToggleMirror: outName = L"Toggle Camera Mirror"; outAutoId = L"ToggleMirror"; return;
        case HitAction::QuickAction: outName = L"Quick Action"; outAutoId = L"QuickAction_" + std::to_wstring(hz.payload); return;
        case HitAction::ToggleTodo: outName = L"Toggle To-Do"; outAutoId = L"ToggleTodo_" + std::to_wstring(hz.payload); return;
        case HitAction::DeleteTodo: outName = L"Delete To-Do"; outAutoId = L"DeleteTodo_" + std::to_wstring(hz.payload); return;
        case HitAction::AddTodoFromClip: outName = L"Add To-Do From Clipboard"; outAutoId = L"AddTodoFromClip"; return;
        case HitAction::EditTodoStart: outName = L"New To-Do"; outAutoId = L"EditTodoStart"; return;
        case HitAction::EditNoteStart: outName = L"Edit Quick Note"; outAutoId = L"EditNoteStart"; return;
        case HitAction::PasteNoteFromClip: outName = L"Paste Clipboard to Note"; outAutoId = L"PasteNoteFromClip"; return;
        case HitAction::ShelfOpen: outName = L"Open Shelf Item"; outAutoId = L"ShelfOpen_" + std::to_wstring(hz.payload); return;
        case HitAction::ShelfCopyPath: outName = L"Copy Shelf Item"; outAutoId = L"ShelfCopy_" + std::to_wstring(hz.payload); return;
        case HitAction::ShelfConvert: outName = L"Convert Image"; outAutoId = L"ShelfConvert_" + std::to_wstring(hz.payload); return;
        case HitAction::ShelfExportPdf: outName = L"Export Shelf to PDF"; outAutoId = L"ShelfExportPdf"; return;
        case HitAction::ShelfRemove: outName = L"Remove Shelf Item"; outAutoId = L"ShelfRemove_" + std::to_wstring(hz.payload); return;
        case HitAction::ShelfPasteImg: outName = L"Paste Image to Shelf"; outAutoId = L"ShelfPasteImg"; return;
        case HitAction::ShelfFilterType: outName = L"Filter Shelf"; outAutoId = L"ShelfFilter_" + std::to_wstring(hz.payload); return;
        case HitAction::ShelfTogglePhone: outName = L"Toggle Phone Drop Server"; outAutoId = L"ShelfTogglePhone"; return;
        case HitAction::ShelfClear: outName = L"Clear Shelf"; outAutoId = L"ShelfClear"; return;
        case HitAction::RefreshWeather: outName = L"Refresh Weather"; outAutoId = L"RefreshWeather"; return;
        case HitAction::SystemSubTab: outName = (hz.payload == 1) ? L"Ports Subtab" : L"Telemetry Subtab"; outAutoId = L"SystemSubTab_" + std::to_wstring(hz.payload); return;
        case HitAction::SystemPingNow: outName = L"Ping Network"; outAutoId = L"SystemPingNow"; return;
        case HitAction::DevPortOpen: outName = L"Open Port in Browser"; outAutoId = L"DevPortOpen_" + std::to_wstring(hz.payload); return;
        case HitAction::DevPortKill: outName = L"Terminate Process"; outAutoId = L"DevPortKill_" + std::to_wstring(hz.payload); return;
        case HitAction::ClipCopy: outName = L"Copy Clipboard Entry"; outAutoId = L"ClipCopy_" + std::to_wstring(hz.payload); return;
        case HitAction::ClipTranslate: outName = L"Translate Clipboard Entry"; outAutoId = L"ClipTranslate_" + std::to_wstring(hz.payload); return;
        case HitAction::ClipClear: outName = L"Clear Clipboard History"; outAutoId = L"ClipClear"; return;
        case HitAction::TimerPreset: outName = L"Timer Preset"; outAutoId = L"TimerPreset_" + std::to_wstring(hz.payload); return;
        case HitAction::TimerStartPause: outName = L"Start or Pause Timer"; outAutoId = L"TimerStartPause"; return;
        case HitAction::TimerReset: outName = L"Reset Timer"; outAutoId = L"TimerReset"; return;
        case HitAction::TimerAdjust: outName = (hz.payload >= 0) ? L"Add One Minute" : L"Subtract One Minute"; outAutoId = L"TimerAdjust"; return;
        case HitAction::MediaShuffle: outName = L"Toggle Shuffle"; outAutoId = L"MediaShuffle"; return;
        case HitAction::MediaRepeat: outName = L"Toggle Repeat"; outAutoId = L"MediaRepeat"; return;
        case HitAction::AiSubTab:
            outName = L"AI Subtab " + std::to_wstring(hz.payload);
            outAutoId = L"AiSubTab_" + std::to_wstring(hz.payload);
            return;
        case HitAction::AiStartEdit: outName = L"Ask Input"; outAutoId = L"AiStartEdit"; return;
        case HitAction::AiAskFirstAccept: outName = L"Ask First Yes"; outAutoId = L"AiAskFirstAccept"; return;
        case HitAction::AiAskFirstDecline: outName = L"Ask First No"; outAutoId = L"AiAskFirstDecline"; return;
        case HitAction::AiCopilotToggle: outName = L"Toggle Live Meeting Copilot"; outAutoId = L"AiCopilotToggle"; return;
        case HitAction::AiCopilotProfile: outName = L"Cycle Copilot Profile"; outAutoId = L"AiCopilotProfile"; return;
        case HitAction::AiCopilotMic: outName = L"Toggle Copilot Mic Capture"; outAutoId = L"AiCopilotMic"; return;
        case HitAction::AiCopilotAuto: outName = L"Toggle Copilot Auto Answer"; outAutoId = L"AiCopilotAuto"; return;
        case HitAction::AiCopilotScreenAsk: outName = L"Analyze Screen With Copilot"; outAutoId = L"AiCopilotScreenAsk"; return;
        case HitAction::AiCopilotContext: outName = L"Edit Copilot Context"; outAutoId = L"AiCopilotContext"; return;
        case HitAction::AiCopilotScroll: outName = (hz.payload < 0) ? L"Scroll Copilot Up" : L"Scroll Copilot Down"; outAutoId = L"AiCopilotScroll"; return;
        case HitAction::AiCopilotCopy: outName = L"Copy Copilot Answer"; outAutoId = L"AiCopilotCopy"; return;
        case HitAction::AiOcrSnip: outName = L"Offline OCR Screen Snip"; outAutoId = L"AiOcrSnip"; return;
        case HitAction::ShelfOcr: outName = L"Extract Text via Offline OCR"; outAutoId = L"ShelfOcr_" + std::to_wstring(hz.payload); return;
        case HitAction::NotifActivate: outName = L"Copy Windows Notification"; outAutoId = L"NotifActivate"; return;
        case HitAction::NotifDismiss: outName = L"Dismiss Notification"; outAutoId = L"NotifDismiss"; return;
        case HitAction::SettingStealth: outName = L"Toggle Stealth Overlay"; outAutoId = L"SettingStealth"; return;
        case HitAction::SettingClickThrough: outName = L"Toggle Click-Through"; outAutoId = L"SettingClickThrough"; return;
        case HitAction::SettingStealthOpacity: outName = L"Cycle Stealth Opacity"; outAutoId = L"SettingStealthOpacity"; return;
        case HitAction::OpenUserTheme: outName = L"Open User theme.json"; outAutoId = L"OpenUserTheme"; return;
        case HitAction::RunUserPlugin: outName = L"Run Plugin " + std::to_wstring(hz.payload); outAutoId = L"RunUserPlugin_" + std::to_wstring(hz.payload); return;
        default: outName = L"Island Control"; outAutoId = L"Control_" + std::to_wstring(static_cast<int>(hz.action)); return;
    }
}

void FluidicIslandApp::Tick() {
    RefreshFluidicWallTheme();
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - lastFrame_).count();
    lastFrame_ = now;
    static bool sPrevFast = false;
    if (!sPrevFast && fastTimerActive_) {
        dt = std::min(dt, 0.016f);
    }
    sPrevFast = fastTimerActive_;
    dt = std::clamp(dt, 0.001f, 0.033f);
    static const auto sAnimOrigin = std::chrono::steady_clock::now();
    animTimeSec_ = std::fmod(std::chrono::duration<double>(now - sAnimOrigin).count(), 43200.0);

    if (timer_.running) {
        if (timer_.stopwatch) {
            timer_.elapsedSec += dt;
        } else {
            timer_.remainingSec -= dt;
            if (timer_.remainingSec <= 0.0) {
                timer_.remainingSec = 0.0;
                timer_.running = false;
                timer_.finished = true;
                MessageBeep(MB_ICONINFORMATION);
                SwitchTab(IslandTab::Timers);
                SetExpanded(true);
                ShowNotify(L"Timer Finished!");
            }
        }
    }

    auto stats = sensors_.GetSnapshot();
    auto media = media_.GetSnapshot();
    media_.GetSpectrum(media.spectrum, media.beatEnergy);
    auto s = store_.GetSettings();
    auto weatherSnap = weather_.GetSnapshot();

    // Smooth 120fps playhead extrapolation between SMTC snapshots
    std::wstring trackKey = media.title + L"|" + media.artist + L"|" + media.appId;
    if (trackKey != lastTrackKey_ || std::fabs(media.positionSec - smoothPosSec_) > 0.75) {
        lastTrackKey_ = trackKey;
        smoothPosSec_ = media.positionSec;
        lastRawPosSec_ = media.positionSec;
    } else if (media.hasSession && media.isPlaying) {
        smoothPosSec_ += dt * std::clamp(media.playbackRate, 0.25, 4.0);
        if (std::fabs(media.positionSec - lastRawPosSec_) > 0.05) {
            lastRawPosSec_ = media.positionSec;
            smoothPosSec_ += (media.positionSec - smoothPosSec_) * 0.25;
        }
    } else {
        smoothPosSec_ = media.positionSec;
    }
    if (media.durationSec > 0.1) {
        media.positionSec = std::clamp(smoothPosSec_, 0.0, media.durationSec);
    }

    // Request synced lyrics only for music playback (not YouTube/video/series)
    if (media.hasSession && media.isMusic && !media.title.empty() && (showLyrics_ || activeTab_ == IslandTab::Media)) {
        lyrics_.RequestTrack(media.title, media.artist);
    }

    // Bluetooth connect / low-battery Live Activity detection
    if (!btInit_) {
        prevBt_ = stats.btBatteries;
        btInit_ = true;
    } else {
        for (const auto& cur : stats.btBatteries) {
            bool found = false;
            int prevPct = 100;
            for (const auto& old : prevBt_) {
                if (_wcsicmp(old.name.c_str(), cur.name.c_str()) == 0) {
                    found = true;
                    prevPct = old.percent;
                    break;
                }
            }
            if (!found && s.enableNotifications) {
                wchar_t msg[128];
                swprintf_s(msg, L"%s connected (%d%%)", cur.name.c_str(), cur.percent);
                btToastText_ = msg;
                btToast_ = 2.4f;
                EnsureFastTimer();
            } else if (s.enableNotifications && cur.percent <= 20 && prevPct > 20) {
                wchar_t msg[128];
                swprintf_s(msg, L"Low Battery: %s (%d%%)", cur.name.c_str(), cur.percent);
                btToastText_ = msg;
                btToast_ = 2.6f;
                EnsureFastTimer();
            }
        }
        prevBt_ = stats.btBatteries;
    }

    // Collapse and clear manual visibility pin whenever a new fullscreen session begins
    static bool prevRawFs = false;
    if (stats.fullscreenAppActive && !prevRawFs) {
        if (expanded_) SetExpanded(false);
        userWantsVisible_ = false;
    }
    prevRawFs = stats.fullscreenAppActive;
    lastFgFsActive_ = stats.fullscreenAppActive;

    // True fullscreen handling — only hide window in Hide mode (fsMode == 0), keep visible for Strip / Always On
    bool fsActive = stats.fullscreenAppActive && !userWantsVisible_;
    bool isStrip = (fsActive && s.fsMode == 1);
    bool shouldHide = (fsActive && s.fsMode == 0);
    static bool wasHiddenFs = false;
    if (shouldHide && !wasHiddenFs) {
        ShowWindow(hwnd_, SW_HIDE);
    } else if (!shouldHide && wasHiddenFs) {
        ShowWindow(hwnd_, SW_SHOWNA);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    wasHiddenFs = shouldHide;
    hideSpring_.target = shouldHide ? 1.0f : 0.0f;
    // Safety: if user manually wants it visible, force hide spring to 0 so it never stays hidden
    if (userWantsVisible_) {
        hideSpring_.Snap(0.0f);
        hideSpring_.target = 0.0f;
    }

    bool expMoving = expandSpring_.Step(dt, expanded_ ? 11.5f : 13.5f, expanded_ ? 0.84f : 0.96f);
    bool hideMoving = hideSpring_.Step(dt, 14.0f, 0.85f);

    dodgeSpring_.target = ComputeTargetDodgeDip();
    bool dodgeMoving = draggingIsland_ ? false : dodgeSpring_.Step(dt, 12.0f, 0.85f);

    float monDipW = static_cast<float>(monRight_ - monLeft_) / dpiScale_;
    float winMinDip = static_cast<float>(monLeft_ - baseX_) / dpiScale_;
    float winMaxDip = static_cast<float>(std::max(monLeft_, monRight_ - physW_) - baseX_) / dpiScale_;
    float winShiftDip = std::clamp(dodgeSpring_.val, winMinDip, winMaxDip);
    float maxExtraDip = std::max(0.0f, (IslandRenderer::STAGE_W - collapsedWSpring_.val) * 0.5f - 10.0f);
    float edgeExtraDip = std::clamp(dodgeSpring_.val - winShiftDip, -maxExtraDip, maxExtraDip);

    int targetWinX = std::clamp(baseX_ + static_cast<int>(std::round(winShiftDip * dpiScale_)),
                                monLeft_, std::max(monLeft_, monRight_ - physW_));
    int targetWinY = (s.posMode >= 4) ? baseBotY_ : baseY_;
    if (targetWinX != currentWinX_ || targetWinY != currentWinY_) {
        currentWinX_ = targetWinX;
        currentWinY_ = targetWinY;
        SetWindowPos(hwnd_, HWND_TOPMOST, currentWinX_, currentWinY_, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    }

    POINT curScreen{};
    GetCursorPos(&curScreen);
    RECT wRect{};
    GetWindowRect(hwnd_, &wRect);
    D2D1_POINT_2F curDip{
        static_cast<float>(curScreen.x - wRect.left) / dpiScale_,
        static_cast<float>(curScreen.y - wRect.top) / dpiScale_
    };
    mouseDip_ = curDip;

    auto b = renderer_.GetCurrentBounds();
    bool browserActive = (s.posMode == 0) && CheckBrowserDodgeActive();
    browserTucked_ = browserActive;
    browserPeekRevealed_ = false;
    tuckSpring_.target = 0.0f;
    bool tuckMoving = tuckSpring_.Step(dt, 16.0f, 0.85f);

    bool over = (curDip.x >= b.left - 8 && curDip.x <= b.right + 8 && curDip.y >= b.top - 8 && curDip.y <= b.bottom + 12);
    hoverSpring_.target = (over && !shouldHide) ? 1.0f : 0.0f;
    bool hovMoving = hoverSpring_.Step(dt, 16.0f, 0.85f);

    float targetH = isStrip ? 20.0f : (s.compactPill ? 28.0f : 34.0f);
    float targetW = isStrip ? 298.0f
                  : ((media.hasSession && media.isPlaying && media.isMusic) ? 326.0f
                  : (timer_.running ? 276.0f : (weatherSnap.ready ? 268.0f : 244.0f)));
    if (!isStrip && expandSpring_.val < 0.15f) {
        if (volumeToast_ > 0.05f || brightnessToast_ > 0.05f || scrollOverlayAlpha_ > 0.05f) {
            targetW = std::max(targetW, 286.0f);
        }
        if (micToast_ > 0.01f) targetW = std::max(targetW, 246.0f);
        if (btToast_ > 0.01f) targetW = std::max(targetW, 294.0f);
        if (notifBannerRemaining_ > 0.02f) targetW = std::max(targetW, 342.0f);
        if (dragHover_ > 0.01f) targetW = 298.0f;
        auto aiSnapTmp = assistant_.GetSnapshot();
        if (aiSnapTmp.askFirst.active || morningBannerActive_ ||
            aiSnapTmp.phase == AssistantPhase::Listening ||
            aiSnapTmp.phase == AssistantPhase::Dictating ||
            aiSnapTmp.phase == AssistantPhase::Thinking ||
            aiSnapTmp.phase == AssistantPhase::HandsWorking) {
            targetW = std::max(targetW, 344.0f);
        }
        targetW += 6.0f * hoverSpring_.val;
        targetH += 1.5f * hoverSpring_.val;
    }
    (void)monDipW;
    collapsedWSpring_.target = targetW;
    collapsedHSpring_.target = targetH;
    bool cwMoving = collapsedWSpring_.Step(dt, 14.0f, 0.80f);
    bool chMoving = collapsedHSpring_.Step(dt, 16.0f, 0.82f);

    bool tabPillMoving = tabSlideSpring_.Step(dt, 18.0f, 0.82f);
    bool tabSlideMoving = tabContentSlide_.Step(dt, 20.0f, 0.85f);
    bool pressMoving = pressSpring_.Step(dt, 24.0f, 0.75f);

    volumeBarSpring_.target = media.masterMuted ? 0.0f : media.masterVolume;
    bool volMoving = volumeBarSpring_.Step(dt, 20.0f, 0.86f);
    brightBarSpring_.target = static_cast<float>(brightnessPct_);
    bool brMoving = brightBarSpring_.Step(dt, 20.0f, 0.86f);

    if (volumeToast_ > 0.0f) volumeToast_ = std::max(0.0f, volumeToast_ - dt * 0.85f);
    if (brightnessToast_ > 0.0f) brightnessToast_ = std::max(0.0f, brightnessToast_ - dt * 0.85f);
    float wantScrollOverlay = (volumeToast_ > 0.15f || brightnessToast_ > 0.15f) ? 1.0f : 0.0f;
    bool overlayMoving = (std::fabs(scrollOverlayAlpha_ - wantScrollOverlay) > 0.005f);
    SmoothBlend(scrollOverlayAlpha_, wantScrollOverlay, dt, 14.0f, 7.5f);
    if (micToast_ > 0.0f) micToast_ = std::max(0.0f, micToast_ - dt * 0.75f);
    if (btToast_ > 0.0f) btToast_ = std::max(0.0f, btToast_ - dt * 0.65f);
    if (statusToastAlpha_ > 0.0f) statusToastAlpha_ = std::max(0.0f, statusToastAlpha_ - dt * 0.65f);
    if (notifBannerRemaining_ > 0.0f) {
        notifBannerRemaining_ = std::max(0.0f, notifBannerRemaining_ - dt);
        notifBannerAlpha_ = std::clamp(notifBannerRemaining_ * 2.5f, 0.0f, 1.0f);
    } else {
        notifBannerAlpha_ = 0.0f;
    }
    if (tabFadeAlpha_ < 1.0f) tabFadeAlpha_ = std::min(1.0f, tabFadeAlpha_ + dt * 7.5f);
    RefreshUserThemeAndPlugins();

    if (over && !shouldHide) {
        if (!insideBounds_) {
            insideBounds_ = true;
            hoverStart_ = now;
        }
        leaveStart_ = now;
        bool scrollOverlayBlocking = (volumeToast_ > 0.15f || brightnessToast_ > 0.15f || scrollOverlayAlpha_ > 0.08f);
        bool recentDragBlocking = draggingIsland_ ||
            (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastDragEnd_).count() < 500);
        if (!expanded_ && s.autoExpandOnHover && !scrollOverlayBlocking && !recentDragBlocking &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - hoverStart_).count() > 210) {
            SetExpanded(true);
        }
    } else {
        if (insideBounds_) {
            insideBounds_ = false;
            leaveStart_ = now;
        }
        if (expanded_ && dragHover_ < 0.1f && draggingAction_ == HitAction::None) {
            bool farAway = (s.posMode >= 4)
                ? (curDip.y < b.top - 28.0f || curDip.x < b.left - 30.0f || curDip.x > b.right + 30.0f)
                : (curDip.y > b.bottom + 28.0f || curDip.x < b.left - 30.0f || curDip.x > b.right + 30.0f);
            bool clickedOut = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) && !over;
            if (clickedOut && !prevMouseDownOutside_) {
                SetExpanded(false);
            }
            prevMouseDownOutside_ = clickedOut;
            if (farAway && s.autoExpandOnHover &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - leaveStart_).count() > s.collapseDelayMs) {
                SetExpanded(false);
            }
        } else {
            prevMouseDownOutside_ = false;
        }
    }

    RenderModel model;
    model.expandProgress = expandSpring_.val;
    model.hideProgress = hideSpring_.val;
    model.tuckProgress = tuckSpring_.val;
    model.edgeOffsetDip = edgeExtraDip;
    model.hoverBoost = hoverSpring_.val;
    model.pressAmount = pressSpring_.val;
    model.collapsedW = collapsedWSpring_.val;
    model.collapsedH = collapsedHSpring_.val;
    model.volumeVisual = volumeBarSpring_.val;
    model.brightnessVisual = brightBarSpring_.val;
    model.volumeToast = volumeToast_;
    model.brightnessToast = brightnessToast_;
    model.scrollOverlayAlpha = scrollOverlayAlpha_;
    model.scrollOverlayIsBright = scrollOverlayIsBright_;
    model.brightnessPercent = brightnessPct_;
    model.micToast = micToast_;
    model.btToast = btToast_;
    model.btToastText = btToastText_;
    model.dragHover = dragHover_;
    model.isStripMode = isStrip;
    model.activeTab = activeTab_;
    model.tabPillPos = tabSlideSpring_.val;
    model.tabSlideOffset = tabContentSlide_.val;
    model.tabFadeAlpha = tabFadeAlpha_;
    model.dtSec = dt;
    model.mousePos = mouseDip_;
    model.animTimeSec = animTimeSec_;
    model.media = std::move(media);
    model.hasSyncedWaves = (hasSyncedWaveTelemetry_ && liveThemeLiquidGlass_);
    model.liveThemeLiquidGlass = liveThemeLiquidGlass_;
    model.syncedBeat = hasSyncedWaveTelemetry_ ? syncedBeat_ : model.media.beatEnergy;
    model.syncedAudioBlend = hasSyncedWaveTelemetry_ ? syncedAudioBlend_ : (model.media.isPlaying ? 1.0f : 0.0f);
    for (int i = 0; i < 6; i++) {
        model.syncedSpectrum[i] = hasSyncedWaveTelemetry_ ? syncedSpectrum_[i] : model.media.spectrum[i];
    }
    if (hasSyncedWaveTelemetry_ && model.syncedBeat > model.media.beatEnergy) {
        model.media.beatEnergy = model.syncedBeat;
    }
    model.showLyrics = showLyrics_;
    if (showLyrics_ && activeTab_ == IslandTab::Media) {
        lyrics_.GetSnapshot(model.lyrics, model.lyricsLoading);
    }
    model.mirrorActive = mirrorActive_;
    if (mirrorActive_ && mirror_.IsRunning()) {
        if (mirror_.GetFrame(mirrorFrameBuf_, mirrorW_, mirrorH_, mirrorVer_)) {
            model.mirrorBgra = &mirrorFrameBuf_;
            model.mirrorW = mirrorW_;
            model.mirrorH = mirrorH_;
            model.mirrorVer = mirrorVer_;
        }
    }
    model.phoneShareActive = phoneShare_.IsRunning();
    if (model.phoneShareActive) {
        model.phoneShareUrl = phoneShare_.GetUrl();
        model.qrModules = phoneShare_.GetQrModules();
        model.qrSize = phoneShare_.GetQrSize();
    }
    model.editMode = editMode_;
    model.editBuffer = editBuffer_;
    model.systemSubTab = systemSubTab_;
    model.weather = weatherSnap;
    model.hasWallpaperAccent = hasWallpaperAccent_;
    model.wallpaperAccent = wallpaperAccent_;
    model.hasFluidicWallTheme = hasFluidicWallTheme_;
    model.pulseWallStyle = pulseWallStyle_;
    model.pulseWallPrim = pulseWallPrim_;
    model.pulseWallSec = pulseWallSec_;
    model.liveThemeSynced = liveThemeSynced_;
    model.liveThemePlaying = liveThemePlaying_;
    model.stats = std::move(stats);
    model.shelf = store_.GetShelf();
    model.clips = store_.GetClipboardHistory();
    model.todos = store_.GetTodos();
    model.quickNote = store_.GetQuickNote();
    model.timer = timer_;
    model.settings = s;
    model.monitorCount = monitorCount_;
    model.statusToast = statusToast_;
    model.statusToastAlpha = statusToastAlpha_;
    model.activeNotif = activeNotif_;
    model.notifUnreadCount = notifUnreadCount_;
    model.notifBannerAlpha = notifBannerAlpha_;
    model.userThemeEnabled = userTheme_.enabled;
    model.userAccentColor = userTheme_.accent;
    model.hasUserAccent = userTheme_.hasAccent;
    model.userPlugins = userPlugins_;

    assistant_.Tick(dt);
    model.aiSubTab = aiSubTab_;
    model.aiState = assistant_.GetSnapshot();
    model.whisperAvailable = assistant_.IsWhisperAvailable();
    model.whisperDownloading = assistant_.IsWhisperDownloading();
    if (expanded_ && activeTab_ == IslandTab::AI) {
        model.vaultFolders = vault_.GetFolders();
        model.vaultDeadlines = vault_.GetDeadlines();
        model.constellation = vault_.GetConstellation();
        model.routines = vault_.GetRoutines();
        model.guides = vault_.GetGuides();
        model.watches = vault_.GetWatches();
        model.diary = vault_.GetRecentDiary(6);
        model.morning = vault_.GetMorningConfig();
    }
    if (!morningOfferDone_ && animTimeSec_ > 2.5) {
        morningOfferDone_ = true;
        if (vault_.ShouldOfferMorningToday()) {
            morningBannerActive_ = true;
            morningCountdownSec_ = 5.0f;
        }
    }
    if (morningBannerActive_) {
        morningCountdownSec_ -= dt;
        if (morningCountdownSec_ <= 0.0f) {
            morningBannerActive_ = false;
            auto mc = vault_.GetMorningConfig();
            if (mc.mode == 0) {
                vault_.MarkMorningRanToday();
                ShowToast(L"Morning Brief ready in AI tab");
            } else {
                vault_.MarkMorningRanToday();
            }
        }
    }

    // --- Three-layer theme blending (synced with FluidicWall taskbar) ---
    static float songBlend_ = 0.0f;
    static float audioBlend_ = 0.0f;
    static float screenBlend_ = 0.0f;

    // When FluidicWall is active, it takes absolute priority — no song/screen overrides.
    bool pwActive = (model.hasFluidicWallTheme && model.pulseWallStyle >= 0 && model.pulseWallStyle <= 12);

    // 1. Wallpaper adaptive colors (base layer)
    D2D1_COLOR_F baseA, baseB;
    if (pwActive) {
        baseA = model.pulseWallPrim;
        baseB = model.pulseWallSec;
    } else if (model.hasWallpaperAccent) {
        baseA = model.wallpaperAccent;
        baseB = model.wallpaperAccent;
    } else {
        baseA = D2D1::ColorF(0.35f, 0.80f, 1.00f, 1.0f);
        baseB = D2D1::ColorF(0.42f, 0.56f, 0.98f, 1.0f);
    }

    // 2. Song cover colors — when FluidicWall live theme is synced, liveA/liveB already reflect song cover vs wallpaper cleanly
    float wantSong = (!model.liveThemeSynced && model.media.songColorsAvailable && model.media.isPlaying) ? 1.0f : 0.0f;
    D2D1_COLOR_F songA = baseA;
    D2D1_COLOR_F songB = baseB;
    if (wantSong > 0.0f) {
        songA = model.media.songPrimary;
        songB = model.media.songSecondary;
    }
    if (!s.smoothColorTransitions) {
        songBlend_ = wantSong;
    } else {
        SmoothBlend(songBlend_, wantSong, dt, 5.0f, 3.2f);
    }
    D2D1_COLOR_F liveA = LerpColorF(baseA, songA, songBlend_);
    D2D1_COLOR_F liveB = LerpColorF(baseB, songB, songBlend_);

    // Keep idle/paused/non-music strictly on wallpaper or song cover (never hijack with arbitrary app windows)
    float wantScreen = 0.0f;
    if (wantScreen > 0.0f) {
        screenBlend_ = std::min(1.0f, screenBlend_ + 0.03f);
    } else {
        screenBlend_ = std::max(0.0f, screenBlend_ - 0.05f);
    }

    // Audio blend — pulses accent brightness with beat energy when PulseMus is enabled
    if (!s.pulseToMusic) {
        model.media.beatEnergy = 0.0f;
    }
    float wantAudio = (s.pulseToMusic && model.media.isPlaying && model.media.beatEnergy > 0.02f) ? 0.3f : 0.0f;
    if (!s.smoothColorTransitions) {
        audioBlend_ = wantAudio;
    } else {
        SmoothBlend(audioBlend_, wantAudio, dt, 9.5f, 3.6f);
    }
    if (audioBlend_ > 0.001f) {
        float pulse = 1.0f + model.media.beatEnergy * 0.3f * audioBlend_;
        liveA.r = std::min(1.0f, liveA.r * pulse);
        liveA.g = std::min(1.0f, liveA.g * pulse);
        liveA.b = std::min(1.0f, liveA.b * pulse);
        liveB.r = std::min(1.0f, liveB.r * pulse);
        liveB.g = std::min(1.0f, liveB.g * pulse);
        liveB.b = std::min(1.0f, liveB.b * pulse);
    }

    model.songBlend = songBlend_;
    model.audioBlend = audioBlend_;
    model.screenBlend = screenBlend_;
    model.adaptiveAccent = liveA;
    model.adaptiveSecondary = liveB;

    overlay_.SetAccentColor(liveA);
    overlay_.Tick(dt, animTimeSec_);

    renderer_.Render(model);

    {
        POINT org{0, 0};
        ClientToScreen(hwnd_, &org);
        D2D1_RECT_F b = renderer_.GetCurrentBounds();
        UiaRect uiaRoot{
            static_cast<double>(org.x) + static_cast<double>(b.left * dpiScale_),
            static_cast<double>(org.y) + static_cast<double>(b.top * dpiScale_),
            static_cast<double>((b.right - b.left) * dpiScale_),
            static_cast<double>((b.bottom - b.top) * dpiScale_)
        };
        const auto& hits = renderer_.GetHits();
        std::vector<fluidic_uia::ElementDesc> uiaItems;
        uiaItems.reserve(hits.size());
        int nextId = 1;
        for (const auto& hz : hits) {
            if (hz.action == HitAction::None || hz.rect.right <= hz.rect.left || hz.rect.bottom <= hz.rect.top) continue;
            fluidic_uia::ElementDesc d;
            d.runtimeId = nextId++;
            DescribeHitZone(hz, expanded_, d.name, d.automationId);
            d.controlType = UIA_ButtonControlTypeId;
            d.rect.left = static_cast<double>(org.x) + static_cast<double>(hz.rect.left * dpiScale_);
            d.rect.top = static_cast<double>(org.y) + static_cast<double>(hz.rect.top * dpiScale_);
            d.rect.width = static_cast<double>((hz.rect.right - hz.rect.left) * dpiScale_);
            d.rect.height = static_cast<double>((hz.rect.bottom - hz.rect.top) * dpiScale_);
            d.invocable = true;
            d.tagA = static_cast<int>(hz.action);
            d.tagB = hz.payload;
            d.centerDipX = (hz.rect.left + hz.rect.right) * 0.5f;
            d.centerDipY = (hz.rect.top + hz.rect.bottom) * 0.5f;
            uiaItems.push_back(std::move(d));
        }
        uia_.UpdateSnapshot(uiaRoot, std::move(uiaItems));
    }

    bool needFast = !shouldHide && (expMoving || hideMoving || tuckMoving || hovMoving || dodgeMoving ||
                    cwMoving || chMoving || tabPillMoving || tabSlideMoving ||
                    pressMoving || volMoving || brMoving ||
                    expanded_ || (model.media.isPlaying && model.media.isMusic) || model.media.beatEnergy > 0.02f ||
                    (hasSyncedWaveTelemetry_ && liveThemeLiquidGlass_ &&
                     (liveThemePlaying_ || syncedAudioBlend_ > 0.02f || syncedBeat_ > 0.02f)) ||
                    timer_.running || volumeToast_ > 0.0f || brightnessToast_ > 0.0f ||
                    overlayMoving || scrollOverlayAlpha_ > 0.01f ||
                    micToast_ > 0.0f || btToast_ > 0.0f || statusToastAlpha_ > 0.0f ||
                    tabFadeAlpha_ < 1.0f || insideBounds_ || browserPeekRevealed_ || mirrorActive_ ||
                    overlay_.HasActiveVisuals() || morningBannerActive_ || notifBannerAlpha_ > 0.01f ||
                    model.aiState.phase != AssistantPhase::Idle ||
                    model.aiState.copilot.active || model.aiState.copilot.streaming);
    bool wantAmbient = !needFast && !shouldHide && hasSyncedWaveTelemetry_ && liveThemeLiquidGlass_;
    if (needFast && !fastTimerActive_) {
        if (ambientTimerActive_) {
            KillTimer(hwnd_, TIMER_AMBIENT);
            ambientTimerActive_ = false;
        }
        EnsureFastTimer();
    } else if (!needFast && fastTimerActive_) {
        KillTimer(hwnd_, TIMER_ANIM);
        fastTimerActive_ = false;
        if (timerPeriodActive_) {
            timeEndPeriod(1);
            timerPeriodActive_ = false;
        }
    }
    if (wantAmbient) {
        SYSTEM_POWER_STATUS sps{};
        bool onBat = (GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0);
        if (!ambientTimerActive_ || ambientTimerBat_ != onBat) {
            SetTimer(hwnd_, TIMER_AMBIENT, onBat ? 145 : 95, nullptr);
            ambientTimerActive_ = true;
            ambientTimerBat_ = onBat;
        }
    } else if (ambientTimerActive_) {
        KillTimer(hwnd_, TIMER_AMBIENT);
        ambientTimerActive_ = false;
    }
}

void FluidicIslandApp::ApplyScrub(HitAction act, const D2D1_RECT_F& r, float xDip) {
    float w = r.right - r.left;
    if (w <= 1.0f) return;
    float pct = std::clamp((xDip - r.left) / w, 0.0f, 1.0f);
    if (act == HitAction::VolumeBar) {
        media_.SetMasterVolume(pct);
    } else if (act == HitAction::MediaSeek) {
        auto snap = media_.GetSnapshot();
        if (snap.durationSec > 0.5) {
            media_.Seek(pct * snap.durationSec);
        }
    }
}

void FluidicIslandApp::HandleHit(const HitZone& hz, float xDip) {
    switch (hz.action) {
        case HitAction::SelectTab:
            SwitchTab(static_cast<IslandTab>(std::clamp(hz.payload, 0, static_cast<int>(IslandTab::Count) - 1)));
            break;
        case HitAction::ToggleExpand:
            SetExpanded(!expanded_);
            break;
        case HitAction::MediaPrev: media_.Previous(); break;
        case HitAction::MediaPlayPause: media_.PlayPause(); break;
        case HitAction::MediaNext: media_.Next(); break;
        case HitAction::MediaMute: media_.ToggleMute(); break;
        case HitAction::VolumeBar:
        case HitAction::MediaSeek:
            ApplyScrub(hz.action, hz.rect, xDip);
            break;
        case HitAction::MicToggle: {
            bool muted = media_.ToggleMicMute();
            micToast_ = 1.6f;
            ShowToast(muted ? L"Microphone Muted" : L"Microphone Live");
            break;
        }
        case HitAction::CycleOutput: {
            std::wstring name = media_.CycleOutputDevice();
            if (!name.empty()) ShowToast(L"Out: " + name);
            else ShowToast(L"Single audio output");
            break;
        }
        case HitAction::ToggleLyrics:
            showLyrics_ = !showLyrics_;
            break;
        case HitAction::ToggleMirror:
            if (mirrorActive_) {
                mirror_.Stop();
                mirrorActive_ = false;
            } else {
                if (mirror_.Start()) mirrorActive_ = true;
                else ShowToast(L"No camera detected");
            }
            break;
        case HitAction::QuickAction:
            if (hz.payload == 0) ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
            else if (hz.payload == 1) ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
            else if (hz.payload == 2) ShellExecuteW(nullptr, L"open", L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
            SetExpanded(false);
            break;
        case HitAction::ToggleTodo:
            store_.ToggleTodo(static_cast<size_t>(hz.payload));
            break;
        case HitAction::DeleteTodo:
            store_.DeleteTodo(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AddTodoFromClip: {
            auto clips = store_.GetClipboardHistory();
            if (!clips.empty()) {
                store_.AddTodo(clips[0].preview);
                ShowToast(L"Added Clipboard to To-Dos");
            } else {
                ShowToast(L"Copy text first to add");
            }
            break;
        }
        case HitAction::EditTodoStart:
            EnterEditMode(1);
            break;
        case HitAction::EditNoteStart:
            EnterEditMode(2);
            break;
        case HitAction::PasteNoteFromClip: {
            auto clips = store_.GetClipboardHistory();
            if (!clips.empty()) {
                store_.SetQuickNote(clips[0].text);
                if (editMode_ == 2) editBuffer_ = clips[0].text;
                ShowToast(L"Note updated");
            }
            break;
        }
        case HitAction::ShelfOpen: {
            auto sh = store_.GetShelf();
            if (static_cast<size_t>(hz.payload) < sh.size()) {
                ShellExecuteW(nullptr, L"open", sh[hz.payload].path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        }
        case HitAction::ShelfCopyPath: {
            std::wstring msg = store_.CopyShelfItem(hwnd_, static_cast<size_t>(hz.payload));
            if (!msg.empty()) ShowToast(msg);
            break;
        }
        case HitAction::ShelfConvert: {
            std::wstring msg = store_.ConvertShelfImage(static_cast<size_t>(hz.payload));
            ShowToast(msg.empty() ? L"Convert failed" : msg);
            break;
        }
        case HitAction::ShelfExportPdf: {
            std::wstring pdf = store_.ExportShelfImagesToPdf();
            if (!pdf.empty()) {
                ShowToast(L"Exported PDF to Shelf!");
                ShellExecuteW(nullptr, L"open", pdf.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else {
                ShowToast(L"Add images to Shelf first");
            }
            break;
        }
        case HitAction::RefreshWeather:
            weather_.Refresh(true);
            ShowToast(L"Refreshing weather...");
            break;
        case HitAction::SystemSubTab:
            systemSubTab_ = hz.payload;
            break;
        case HitAction::SystemPingNow:
            sensors_.RefreshNow();
            ShowToast(L"Refreshing ping & ports...");
            break;
        case HitAction::DevPortOpen: {
            wchar_t url[64];
            swprintf_s(url, L"http://localhost:%d", hz.payload);
            ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case HitAction::DevPortKill:
            if (sensors_.KillProcessByPid(static_cast<uint32_t>(hz.payload))) ShowToast(L"Process terminated");
            else ShowToast(L"Access denied (elevated)");
            break;
        case HitAction::ShelfRemove:
            store_.RemoveShelfItem(static_cast<size_t>(hz.payload));
            break;
        case HitAction::ShelfPasteImg:
            if (store_.PasteClipboardImageToShelf(hwnd_)) ShowToast(L"Image saved to Shelf");
            else ShowToast(L"No image on Clipboard");
            break;
        case HitAction::ShelfTogglePhone:
            if (phoneShare_.IsRunning()) {
                phoneShare_.Stop();
                ShowToast(L"Phone Drop stopped");
            } else {
                std::wstring shelfDir = GetDataDir() + L"\\shelf";
                CreateDirectoryW(shelfDir.c_str(), nullptr);
                bool ok = phoneShare_.Start(
                    shelfDir,
                    [this](const std::vector<std::wstring>& files) {
                        store_.AddShelfFiles(files);
                        ShowToast(L"Received file from Phone!");
                    },
                    [this](const std::wstring& txt) {
                        store_.AddClipText(txt);
                        ShowToast(L"Received text from Phone!");
                    },
                    [this]() { return store_.GetShelf(); }
                );
                ShowToast(ok ? L"Scan QR on phone Wi-Fi" : L"Failed to start server");
            }
            break;
        case HitAction::ShelfClear:
            store_.ClearShelf();
            ShowToast(L"Shelf cleared");
            break;
        case HitAction::ClipCopy: {
            auto clips = store_.GetClipboardHistory();
            if (static_cast<size_t>(hz.payload) < clips.size()) {
                store_.CopyTextToClipboard(hwnd_, clips[hz.payload].text);
                ShowToast(L"Copied to Clipboard");
            }
            break;
        }
        case HitAction::ClipTranslate: {
            auto clips = store_.GetClipboardHistory();
            if (static_cast<size_t>(hz.payload) < clips.size()) {
                const auto& c = clips[hz.payload];
                std::wstring url = c.isUrl ? c.text : (L"https://translate.google.com/?sl=auto&tl=en&text=" + UrlEncode(c.text));
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        }
        case HitAction::ClipClear:
            store_.ClearClipboardHistory();
            ShowToast(L"History cleared");
            break;
        case HitAction::TimerPreset:
            timer_.running = false;
            timer_.finished = false;
            if (hz.payload == 0) {
                timer_.stopwatch = true;
                timer_.elapsedSec = 0.0;
            } else {
                timer_.stopwatch = false;
                timer_.totalSec = static_cast<double>(hz.payload);
                timer_.remainingSec = timer_.totalSec;
            }
            break;
        case HitAction::TimerStartPause:
            timer_.finished = false;
            timer_.running = !timer_.running;
            break;
        case HitAction::TimerReset:
            timer_.running = false;
            timer_.finished = false;
            if (timer_.stopwatch) timer_.elapsedSec = 0.0;
            else timer_.remainingSec = timer_.totalSec;
            break;
        case HitAction::TimerAdjust:
            if (!timer_.stopwatch) {
                timer_.totalSec = std::clamp(timer_.totalSec + hz.payload, 60.0, 7200.0);
                if (!timer_.running) timer_.remainingSec = timer_.totalSec;
                else timer_.remainingSec = std::max(0.0, timer_.remainingSec + hz.payload);
            }
            break;
        case HitAction::SettingTheme: {
            auto s = store_.GetSettings();
            s.themeIndex = (s.themeIndex + 1) % 11;
            store_.UpdateSettings(s);
            static const wchar_t* kThemeNames[] = {L"Liquid Glass", L"Solid Black", L"Candy Glass", L"Light Glass", L"Graphite", L"Cyberpunk", L"Minimal", L"Pastel", L"Neon", L"Monochrome", L"Nature"};
            ShowToast(std::wstring(L"Theme: ") + kThemeNames[s.themeIndex]);
            break;
        }
        case HitAction::SettingShape: {
            auto s = store_.GetSettings();
            s.dockedNotch = !s.dockedNotch;
            store_.UpdateSettings(s);
            ShowToast(s.dockedNotch ? L"Style: Top-Docked Notch" : L"Style: Floating Island");
            break;
        }
        case HitAction::SettingFsMode: {
            auto s = store_.GetSettings();
            s.fsMode = (s.fsMode + 1) % 3;
            store_.UpdateSettings(s);
            static const wchar_t* kFsLbl[] = {L"Fullscreen: Hide", L"Fullscreen: Slim Strip", L"Fullscreen: Always On"};
            ShowToast(kFsLbl[s.fsMode]);
            break;
        }
        case HitAction::SettingHover: {
            auto s = store_.GetSettings();
            s.autoExpandOnHover = !s.autoExpandOnHover;
            store_.UpdateSettings(s);
            ShowToast(s.autoExpandOnHover ? L"Hover to Open: ON" : L"Click to Open: ON");
            break;
        }
        case HitAction::SettingCompact: {
            auto s = store_.GetSettings();
            s.compactPill = !s.compactPill;
            store_.UpdateSettings(s);
            ShowToast(s.compactPill ? L"Notch Size: Slim" : L"Notch Size: Standard");
            break;
        }
        case HitAction::SettingWallSync: {
            auto s = store_.GetSettings();
            s.wallpaperSync = !s.wallpaperSync;
            store_.UpdateSettings(s);
            if (s.wallpaperSync) RefreshWallpaperAccentAsync();
            ShowToast(s.wallpaperSync ? L"Wallpaper Accent: ON" : L"Wallpaper Accent: OFF");
            break;
        }
        case HitAction::SettingPosMode: {
            auto s = store_.GetSettings();
            s.posMode = (s.posMode + 1) % 7;
            store_.UpdateSettings(s);
            static const wchar_t* kPosToast[] = {L"Position: Drag in Browser (Default elsewhere)", L"Position: Fixed Center", L"Position: Fixed Right", L"Position: Fixed Top-Left", L"Position: Fixed Bottom-Left", L"Position: Fixed Bottom-Center", L"Position: Fixed Bottom-Right"};
            ShowToast(kPosToast[s.posMode]);
            break;
        }
        case HitAction::SettingMonitor: {
            auto s = store_.GetSettings();
            s.monitorIndex = (s.monitorIndex + 1) % std::max(1, monitorCount_);
            store_.UpdateSettings(s);
            PositionWindowOnMonitor(s.monitorIndex);
            renderer_.ResizeDpi(dpiScale_);
            ShowToast(L"Moved display");
            break;
        }
        case HitAction::SettingAutostart: {
            auto s = store_.GetSettings();
            s.launchAtLogin = !s.launchAtLogin;
            store_.UpdateSettings(s);
            SyncAutostartRegistry(s.launchAtLogin, true);
            ShowToast(s.launchAtLogin ? L"Autostart enabled" : L"Autostart disabled");
            break;
        }
        case HitAction::SettingCustomAccent: {
            static constexpr uint32_t kCustColors[] = {0x24CCFA, 0xA855F7, 0xFF4D8D, 0x22C55E, 0xF59E0B};
            static constexpr const wchar_t* kCustNames[] = {L"Cyan", L"Violet", L"Rose", L"Mint", L"Gold"};
            auto s = store_.GetSettings();
            if (!s.useCustomAccent) {
                s.useCustomAccent = true;
                s.customAccentColor = kCustColors[0];
                store_.UpdateSettings(s);
                ShowToast(L"Custom Accent: Cyan");
            } else {
                int idx = -1;
                for (int i = 0; i < 5; i++) {
                    if (s.customAccentColor == kCustColors[i]) { idx = i; break; }
                }
                if (idx >= 0 && idx + 1 < 5) {
                    s.customAccentColor = kCustColors[idx + 1];
                    store_.UpdateSettings(s);
                    ShowToast(std::wstring(L"Custom Accent: ") + kCustNames[idx + 1]);
                } else {
                    s.useCustomAccent = false;
                    store_.UpdateSettings(s);
                    ShowToast(L"Custom Accent: OFF (Theme)");
                }
            }
            break;
        }
        case HitAction::SettingPresetTheme: {
            auto s = store_.GetSettings();
            s.presetTheme = (s.presetTheme + 1) % 11;
            if (s.presetTheme < 5) s.presetTheme = 5;
            store_.UpdateSettings(s);
            static const wchar_t* kPresetNames[] = {L"Liquid Glass", L"Solid Black", L"Candy Glass", L"Light Glass", L"Graphite", L"Cyberpunk", L"Minimal", L"Pastel", L"Neon", L"Monochrome", L"Nature"};
            ShowToast(std::wstring(L"Preset: ") + kPresetNames[s.presetTheme]);
            break;
        }
        case HitAction::SettingPosPreset: {
            auto s = store_.GetSettings();
            s.posPreset = (s.posPreset + 1) % 7;
            store_.UpdateSettings(s);
            static const wchar_t* kPosPresetNames[] = {L"Auto", L"Top-Center", L"Top-Right", L"Top-Left", L"Bottom-Center", L"Bottom-Left", L"Bottom-Right"};
            ShowToast(std::wstring(L"Pos Preset: ") + kPosPresetNames[s.posPreset]);
            break;
        }
        case HitAction::SettingTooltips: {
            auto s = store_.GetSettings();
            s.showHoverTooltips = !s.showHoverTooltips;
            store_.UpdateSettings(s);
            if (!s.showHoverTooltips) renderer_.HideTooltip();
            ShowToast(s.showHoverTooltips ? L"Hover Tooltips: ON" : L"Hover Tooltips: OFF");
            break;
        }
        case HitAction::SettingPressFeedback: {
            auto s = store_.GetSettings();
            s.enablePressFeedback = !s.enablePressFeedback;
            store_.UpdateSettings(s);
            ShowToast(s.enablePressFeedback ? L"Press Feedback: ON" : L"Press Feedback: OFF");
            break;
        }
        case HitAction::SettingSmoothColor: {
            auto s = store_.GetSettings();
            s.smoothColorTransitions = !s.smoothColorTransitions;
            store_.UpdateSettings(s);
            ShowToast(s.smoothColorTransitions ? L"Smooth Transitions: ON" : L"Smooth Transitions: OFF");
            break;
        }
        case HitAction::SettingTextureCache: {
            auto s = store_.GetSettings();
            s.textureCaching = !s.textureCaching;
            store_.UpdateSettings(s);
            ShowToast(s.textureCaching ? L"Texture Cache: ON" : L"Texture Cache: OFF");
            break;
        }
        case HitAction::SettingSmartRedraw: {
            auto s = store_.GetSettings();
            s.smartRedraw = !s.smartRedraw;
            store_.UpdateSettings(s);
            ShowToast(s.smartRedraw ? L"Smart Redraw: ON" : L"Smart Redraw: OFF");
            break;
        }
        case HitAction::SettingLowMemory: {
            auto s = store_.GetSettings();
            s.lowMemoryMode = !s.lowMemoryMode;
            store_.UpdateSettings(s);
            ShowToast(s.lowMemoryMode ? L"Low Memory: ON" : L"Low Memory: OFF");
            break;
        }
        case HitAction::SettingEntranceAnim: {
            auto s = store_.GetSettings();
            s.entranceAnimation = !s.entranceAnimation;
            store_.UpdateSettings(s);
            ShowToast(s.entranceAnimation ? L"Entrance Anim: ON" : L"Entrance Anim: OFF");
            break;
        }
        case HitAction::SettingExitAnim: {
            auto s = store_.GetSettings();
            s.exitAnimation = !s.exitAnimation;
            store_.UpdateSettings(s);
            ShowToast(s.exitAnimation ? L"Exit Anim: ON" : L"Exit Anim: OFF");
            break;
        }
        case HitAction::SettingPulseMusic: {
            auto s = store_.GetSettings();
            s.pulseToMusic = !s.pulseToMusic;
            store_.UpdateSettings(s);
            ShowToast(s.pulseToMusic ? L"Music Pulse: ON" : L"Music Pulse: OFF");
            break;
        }
        case HitAction::SettingVolumeViz: {
            auto s = store_.GetSettings();
            s.volumeVisualization = !s.volumeVisualization;
            store_.UpdateSettings(s);
            if (!s.volumeVisualization) {
                volumeToast_ = 0.0f;
                brightnessToast_ = 0.0f;
            }
            ShowToast(s.volumeVisualization ? L"Volume Viz: ON" : L"Volume Viz: OFF");
            break;
        }
        case HitAction::SettingNotifications: {
            auto s = store_.GetSettings();
            s.enableNotifications = !s.enableNotifications;
            store_.UpdateSettings(s);
            toastWatcher_.SetEnabled(s.enableNotifications);
            if (!s.enableNotifications) {
                btToast_ = 0.0f;
                notifBannerRemaining_ = 0.0f;
                notifBannerAlpha_ = 0.0f;
            }
            ShowToast(s.enableNotifications ? L"Notifications: ON" : L"Notifications: OFF");
            break;
        }
        case HitAction::SettingNotifFilters: {
            auto s = store_.GetSettings();
            s.notifAppFilters = !s.notifAppFilters;
            store_.UpdateSettings(s);
            ShowToast(s.notifAppFilters ? L"App Filters: ON" : L"App Filters: OFF");
            break;
        }
        case HitAction::SettingQuickReply: {
            auto s = store_.GetSettings();
            s.quickReplyEnabled = !s.quickReplyEnabled;
            store_.UpdateSettings(s);
            ShowToast(s.quickReplyEnabled ? L"Quick Reply: ON" : L"Quick Reply: OFF");
            break;
        }
        case HitAction::SettingNotifGrouping: {
            auto s = store_.GetSettings();
            s.notifGrouping = !s.notifGrouping;
            store_.UpdateSettings(s);
            ShowToast(s.notifGrouping ? L"Notif Grouping: ON" : L"Notif Grouping: OFF");
            break;
        }
        case HitAction::SettingNotifBadge: {
            auto s = store_.GetSettings();
            s.notifBadge = !s.notifBadge;
            store_.UpdateSettings(s);
            ShowToast(s.notifBadge ? L"Notif Badge: ON" : L"Notif Badge: OFF");
            break;
        }
        case HitAction::SettingNotifPreview: {
            auto s = store_.GetSettings();
            s.notifPreview = !s.notifPreview;
            store_.UpdateSettings(s);
            ShowToast(s.notifPreview ? L"Notif Preview: ON" : L"Notif Preview: OFF");
            break;
        }
        case HitAction::SettingNotifSound: {
            auto s = store_.GetSettings();
            s.notifSound = !s.notifSound;
            store_.UpdateSettings(s);
            ShowToast(s.notifSound ? L"Notif Sound: ON" : L"Notif Sound: OFF");
            break;
        }
        case HitAction::SettingVolumeSliderPill: {
            auto s = store_.GetSettings();
            s.volumeSliderInPill = !s.volumeSliderInPill;
            store_.UpdateSettings(s);
            ShowToast(s.volumeSliderInPill ? L"Vol Slider: ON" : L"Vol Slider: OFF");
            break;
        }
        case HitAction::SettingAcrylic: {
            auto s = store_.GetSettings();
            s.enableAcrylic = !s.enableAcrylic;
            store_.UpdateSettings(s);
            ShowToast(s.enableAcrylic ? L"Acrylic: ON" : L"Acrylic: OFF");
            break;
        }
        case HitAction::SettingDesktopIcons: {
            auto s = store_.GetSettings();
            s.showDesktopIcons = !s.showDesktopIcons;
            store_.UpdateSettings(s);
            SetDesktopIconsVisible(s.showDesktopIcons);
            ShowToast(s.showDesktopIcons ? L"Desktop Icons: ON" : L"Desktop Icons: OFF");
            break;
        }
        case HitAction::ShelfFilterType: {
            auto s = store_.GetSettings();
            s.shelfFilterType = std::clamp(hz.payload, 0, 2);
            store_.UpdateSettings(s);
            static const wchar_t* kFilterLbl[] = {L"Shelf: All", L"Shelf: Images", L"Shelf: Files"};
            ShowToast(kFilterLbl[s.shelfFilterType]);
            break;
        }
        case HitAction::ShelfDragOut:
            {
                auto sh = store_.GetShelf();
                if (static_cast<size_t>(hz.payload) < sh.size()) {
                    std::wstring msg = store_.CopyShelfItem(hwnd_, static_cast<size_t>(hz.payload));
                    ShowToast(L"Drag out: " + sh[static_cast<size_t>(hz.payload)].name);
                }
            }
            break;
        case HitAction::ShelfIngestVault: {
            auto sh = store_.GetShelf();
            if (static_cast<size_t>(hz.payload) < sh.size()) {
                int added = vault_.IngestFile(sh[static_cast<size_t>(hz.payload)].path);
                if (added > 0) {
                    for (const auto& dl : vault_.GetDeadlines()) {
                        if (!dl.done) store_.AddTodo(dl.dateIso + L" · " + dl.title);
                    }
                    ShowToast(L"Added " + std::to_wstring(added) + L" deadline(s) to Vault");
                } else {
                    ShowToast(L"Indexed into Vault");
                }
                aiSubTab_ = 2;
                SwitchTab(IslandTab::AI);
            }
            break;
        }
        case HitAction::AiSubTab:
            aiSubTab_ = std::clamp(hz.payload, 0, 4);
            if (editMode_ != 0 && aiSubTab_ != 0) ExitEditMode(false);
            break;
        case HitAction::AiStartEdit:
            EnterEditMode(3);
            break;
        case HitAction::AiToggleVoice:
            assistant_.ToggleVoiceAsk();
            EnsureFastTimer();
            break;
        case HitAction::AiToggleDictate:
            assistant_.ToggleDictation();
            EnsureFastTimer();
            break;
        case HitAction::AiPointAsk: {
            POINT pt{};
            GetCursorPos(&pt);
            assistant_.TriggerPointAndAsk(pt);
            EnsureFastTimer();
            break;
        }
        case HitAction::AiRedPen:
            assistant_.TriggerRedPenCheck();
            EnsureFastTimer();
            break;
        case HitAction::AiClearOverlay:
            overlay_.ClearAll();
            ShowToast(L"Cleared overlay");
            break;
        case HitAction::AiKeepGuide:
            assistant_.KeepLastPointGuide();
            break;
        case HitAction::AiSaveRoutine:
            assistant_.SaveLastAsRoutine();
            break;
        case HitAction::AiRunRoutine: {
            auto rts = vault_.GetRoutines();
            if (static_cast<size_t>(hz.payload) < rts.size()) {
                assistant_.RunRoutine(rts[static_cast<size_t>(hz.payload)]);
            }
            break;
        }
        case HitAction::AiDeleteRoutine:
            vault_.RemoveRoutine(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AiToggleDeadline:
            vault_.ToggleDeadlineDone(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AiAddFolder: {
            BROWSEINFOW bi{};
            bi.hwndOwner = hwnd_;
            bi.lpszTitle = L"Select Folder for FluidicIsland Vault";
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
            if (pidl) {
                wchar_t fPath[MAX_PATH]{};
                if (SHGetPathFromIDListW(pidl, fPath)) {
                    std::wstring fp = fPath;
                    std::thread([this, fp]() {
                        if (vault_.AddFolder(fp)) ShowToast(L"Folder indexed into Vault");
                        if (IsWindow(hwnd_)) PostMessageW(hwnd_, WM_APP + 220, 0, 0);
                    }).detach();
                }
                CoTaskMemFree(pidl);
            }
            break;
        }
        case HitAction::AiToggleFolder:
            std::thread([this, idx = static_cast<size_t>(hz.payload)]() {
                vault_.ToggleFolder(idx);
                if (IsWindow(hwnd_)) PostMessageW(hwnd_, WM_APP + 220, 0, 0);
            }).detach();
            break;
        case HitAction::AiRemoveFolder:
            std::thread([this, idx = static_cast<size_t>(hz.payload)]() {
                vault_.RemoveFolder(idx);
                if (IsWindow(hwnd_)) PostMessageW(hwnd_, WM_APP + 220, 0, 0);
            }).detach();
            break;
        case HitAction::AiAddWatchFromClip: {
            auto clips = store_.GetClipboardHistory();
            if (!clips.empty() && clips[0].isUrl) {
                vault_.AddWatch(clips[0].text, L"");
                ShowToast(L"Watching URL: " + clips[0].preview.substr(0, 22));
            } else {
                ShowToast(L"Copy an https:// URL first");
            }
            break;
        }
        case HitAction::AiPollWatches:
            if (!watchPollBusy_) {
                watchPollBusy_ = true;
                std::thread([this]() {
                    std::vector<std::wstring> chg;
                    bool any = vault_.PollDueWatches(chg);
                    watchPollBusy_ = false;
                    if (any && !chg.empty()) ShowToast(L"Updated: " + chg[0]);
                    else ShowToast(L"Watches checked");
                    if (hwnd_) PostMessageW(hwnd_, WM_APP + 220, 0, 0);
                }).detach();
            }
            break;
        case HitAction::AiRemoveWatch:
            vault_.RemoveWatch(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AiClearWatchFlag:
            vault_.ClearWatchFlag(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AiRunMorning:
            morningBannerActive_ = false;
            assistant_.RunMorningRoutine();
            break;
        case HitAction::AiSkipMorning:
            morningBannerActive_ = false;
            vault_.MarkMorningRanToday();
            ShowToast(L"Skipped morning brief");
            break;
        case HitAction::AiCycleMorningMode:
            vault_.CycleMorningMode();
            break;
        case HitAction::AiToggleCoach: {
            auto st = assistant_.GetSnapshot();
            if (st.coach.active) assistant_.StopCoach();
            else assistant_.StartCoach(st.coach.trackIdx, st.coach.durationMin);
            break;
        }
        case HitAction::AiCycleCoachTrack: {
            auto st = assistant_.GetSnapshot();
            assistant_.StartCoach((st.coach.trackIdx + 1) % 4, st.coach.durationMin);
            break;
        }
        case HitAction::AiCycleCoachMins: {
            auto st = assistant_.GetSnapshot();
            int nxt = (st.coach.durationMin == 1) ? 3 : ((st.coach.durationMin == 3) ? 5 : ((st.coach.durationMin == 5) ? 10 : 1));
            assistant_.StartCoach(st.coach.trackIdx, nxt);
            break;
        }
        case HitAction::AiPasteKey:
            assistant_.ImportKeyFromClipboard(hwnd_);
            break;
        case HitAction::AiCycleProvider:
            assistant_.CycleProvider();
            break;
        case HitAction::AiToggleHands: {
            auto st = assistant_.GetSnapshot();
            assistant_.SetHandsEnabled(!st.handsEnabled);
            ShowToast(!st.handsEnabled ? L"Hands: ON (Ask First enabled)" : L"Hands: OFF");
            break;
        }
        case HitAction::AiToggleVoiceReply: {
            auto st = assistant_.GetSnapshot();
            assistant_.SetVoiceReply(!st.voiceReply);
            break;
        }
        case HitAction::AiAskFirstAccept:
            assistant_.ResolveAskFirst(true);
            EnsureFastTimer();
            break;
        case HitAction::AiAskFirstDecline:
            assistant_.ResolveAskFirst(false);
            EnsureFastTimer();
            break;
        case HitAction::AiRemoveGuide:
            vault_.RemoveGuide(static_cast<size_t>(hz.payload));
            break;
        case HitAction::AiInstallWhisper:
            assistant_.InstallWhisperAsync();
            ShowToast(L"Setting up Whisper...");
            break;
        case HitAction::AiCopilotToggle:
            assistant_.ToggleLiveCopilot();
            EnsureFastTimer();
            break;
        case HitAction::AiCopilotProfile: {
            assistant_.CycleCopilotProfile();
            auto s = store_.GetSettings();
            s.copilotProfile = assistant_.GetSnapshot().copilot.profile;
            store_.UpdateSettings(s);
            break;
        }
        case HitAction::AiCopilotMic:
            assistant_.ToggleCopilotIncludeMic();
            break;
        case HitAction::AiCopilotAuto:
            assistant_.ToggleCopilotAutoAnswer();
            break;
        case HitAction::AiCopilotScreenAsk:
            assistant_.TriggerCopilotScreenAsk();
            EnsureFastTimer();
            break;
        case HitAction::AiCopilotContext:
            assistant_.OpenCopilotContextFile();
            break;
        case HitAction::AiCopilotScroll:
            assistant_.ScrollCopilotAnswer(hz.payload < 0 ? -42.0f : 42.0f);
            break;
        case HitAction::AiCopilotCopy: {
            auto ans = assistant_.GetSnapshot().copilot.liveAnswer;
            if (!ans.empty()) {
                store_.CopyTextToClipboard(hwnd_, ans);
                ShowToast(L"Copilot answer copied");
            } else {
                ShowToast(L"No Copilot answer yet");
            }
            break;
        }
        case HitAction::AiOcrSnip:
            SetExpanded(false);
            assistant_.RunOcrSnipAndCopy();
            EnsureFastTimer();
            break;
        case HitAction::ShelfOcr: {
            auto sh = store_.GetShelf();
            if (static_cast<size_t>(hz.payload) < sh.size()) {
                std::wstring path = sh[hz.payload].path;
                ShowToast(L"Running offline OCR...");
                std::thread([this, path]() {
                    auto* res = new std::wstring();
                    RunOfflineOcrOnFile(path, *res);
                    if (hwnd_ && IsWindow(hwnd_)) {
                        PostMessageW(hwnd_, WM_APP + 221, 0, reinterpret_cast<LPARAM>(res));
                    } else {
                        delete res;
                    }
                }).detach();
            }
            break;
        }
        case HitAction::NotifActivate: {
            std::wstring combined = activeNotif_.title;
            if (!activeNotif_.body.empty()) {
                if (!combined.empty()) combined += L"\n";
                combined += activeNotif_.body;
            }
            if (!combined.empty()) store_.CopyTextToClipboard(hwnd_, combined);
            toastWatcher_.DismissNotification(activeNotif_.id);
            toastWatcher_.ClearUnread();
            notifBannerRemaining_ = 0.0f;
            notifBannerAlpha_ = 0.0f;
            notifUnreadCount_ = 0;
            activeNotif_ = {};
            ShowToast(L"Copied notification text");
            break;
        }
        case HitAction::NotifDismiss:
            toastWatcher_.DismissNotification(activeNotif_.id);
            toastWatcher_.ClearUnread();
            notifBannerRemaining_ = 0.0f;
            notifBannerAlpha_ = 0.0f;
            notifUnreadCount_ = 0;
            activeNotif_ = {};
            break;
        case HitAction::SettingStealth: {
            auto s = store_.GetSettings();
            s.stealthMode = !s.stealthMode;
            store_.UpdateSettings(s);
            ApplyStealthAndWindowFlags();
            ShowToast(s.stealthMode ? L"Stealth Capture Hide: ON" : L"Stealth Capture Hide: OFF");
            break;
        }
        case HitAction::SettingClickThrough: {
            auto s = store_.GetSettings();
            s.clickThrough = !s.clickThrough;
            store_.UpdateSettings(s);
            ApplyStealthAndWindowFlags();
            ShowToast(s.clickThrough ? L"Click-Through: ON (Alt+Shift+C to exit)" : L"Click-Through: OFF");
            break;
        }
        case HitAction::SettingStealthOpacity: {
            auto s = store_.GetSettings();
            if (s.stealthOpacity > 0.94f) s.stealthOpacity = 0.88f;
            else if (s.stealthOpacity > 0.82f) s.stealthOpacity = 0.74f;
            else if (s.stealthOpacity > 0.66f) s.stealthOpacity = 0.58f;
            else s.stealthOpacity = 1.0f;
            store_.UpdateSettings(s);
            ShowToast(L"Opacity: " + std::to_wstring(static_cast<int>(std::lround(s.stealthOpacity * 100.0f))) + L"%");
            break;
        }
        case HitAction::OpenUserTheme: {
            RefreshUserThemeAndPlugins();
            ShellExecuteW(nullptr, L"open", (GetDataDir() + L"\\theme.json").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            ShowToast(L"Opened theme.json");
            break;
        }
        case HitAction::RunUserPlugin:
            if (hz.payload >= 0 && static_cast<size_t>(hz.payload) < userPlugins_.size()) {
                const auto& p = userPlugins_[static_cast<size_t>(hz.payload)];
                ShellExecuteW(nullptr, L"open", p.cmd.c_str(), p.args.empty() ? nullptr : p.args.c_str(), nullptr, SW_SHOWNORMAL);
                ShowToast(L"Plugin: " + p.title);
            }
            break;
        default: break;
    }
}

LRESULT CALLBACK FluidicIslandApp::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FluidicIslandApp* app = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        app = static_cast<FluidicIslandApp*>(cs->lpCreateParams);
        app->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<FluidicIslandApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return app ? app->WndProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FluidicIslandApp::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msgTaskbarCreated_ != 0 && msg == msgTaskbarCreated_) {
        trayAdded_ = false;
        InitTrayIcon();
        return 0;
    }
    switch (msg) {
        case WM_GETOBJECT:
            if (static_cast<long>(lp) == static_cast<long>(UiaRootObjectId)) {
                return uia_.HandleGetObject(hwnd, wp, lp);
            }
            break;
        case WM_APP + 211: {
            fluidic_uia::ElementDesc d;
            if (uia_.FindByRuntimeId(static_cast<int>(wp), d)) {
                HitZone hz{};
                hz.action = static_cast<HitAction>(d.tagA);
                hz.payload = d.tagB;
                POINT org{0, 0};
                ClientToScreen(hwnd_, &org);
                hz.rect.left = static_cast<float>((d.rect.left - org.x) / dpiScale_);
                hz.rect.top = static_cast<float>((d.rect.top - org.y) / dpiScale_);
                hz.rect.right = static_cast<float>((d.rect.left + d.rect.width - org.x) / dpiScale_);
                hz.rect.bottom = static_cast<float>((d.rect.top + d.rect.height - org.y) / dpiScale_);
                if (store_.GetSettings().enablePressFeedback) {
                    pressSpring_.val = 0.85f;
                    pressSpring_.target = 0.0f;
                    renderer_.TriggerPressFeedback(hz.rect);
                }
                HandleHit(hz, d.centerDipX);
                Tick();
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == TIMER_IDLE) {
                if (!trayAdded_) InitTrayIcon();
                weather_.Refresh(false);
                auto nowT = std::chrono::steady_clock::now();
                if (!watchPollBusy_ && (lastWatchPoll_.time_since_epoch().count() == 0 ||
                    std::chrono::duration_cast<std::chrono::seconds>(nowT - lastWatchPoll_).count() >= 180)) {
                    lastWatchPoll_ = nowT;
                    watchPollBusy_ = true;
                    std::thread([this]() {
                        std::vector<std::wstring> chg;
                        bool any = vault_.PollDueWatches(chg);
                        watchPollBusy_ = false;
                        if (any && !chg.empty()) {
                            ShowToast(L"Page updated: " + chg[0]);
                            if (hwnd_) PostMessageW(hwnd_, WM_APP + 220, 0, 0);
                        }
                    }).detach();
                }
            }
            if (wp == TIMER_FG) {
                // Exact port of companion/src/voice/ptt-chord.js + companion/src/dictate.js
                bool lc = (GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0;
                bool rc = (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
                bool la = (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
                bool ra = (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
                bool ctrl = lc || rc || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
                bool alt  = la || ra || ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
                bool win  = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
                bool shf  = ((GetAsyncKeyState(VK_LSHIFT) | GetAsyncKeyState(VK_RSHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
                bool altGr = lc && ra && !la && !rc;
                bool extraKey = ((GetAsyncKeyState(VK_SPACE) | GetAsyncKeyState('V') | GetAsyncKeyState('D') |
                                  GetAsyncKeyState('P') | GetAsyncKeyState('K') | GetAsyncKeyState('M') |
                                  GetAsyncKeyState('I') | GetAsyncKeyState(VK_DELETE) | GetAsyncKeyState(VK_TAB)) & 0x8000) != 0;

                // 1. Ctrl+Alt Push-to-Talk: starts immediately on down so first syllables are never clipped!
                if (ctrl && alt && !altGr && !win && !shf && !extraKey) {
                    if (!ctrlAltHolding_ && !ctrlAltCancel_) {
                        ctrlAltHolding_ = true;
                        ctrlAltDownAt_ = std::chrono::steady_clock::now();
                        assistant_.BeginHoldVoiceAsk();
                        EnsureFastTimer();
                        Tick();
                    }
                } else {
                    if (ctrlAltHolding_) {
                        auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - ctrlAltDownAt_).count();
                        ctrlAltHolding_ = false;
                        // Cancel if user hit a 3rd key or merely tapped <300ms (TAP_MS)
                        assistant_.StopAudioCaptureAndRun(extraKey || heldMs < 300);
                        EnsureFastTimer();
                        Tick();
                    }
                    ctrlAltCancel_ = extraKey;
                }

                // 2. Ctrl+Win Push-to-Dictate (exact companion/src/dictate.js chord)
                if (ctrl && win && !alt && !shf && !extraKey) {
                    if (!ctrlWinHolding_) {
                        ctrlWinHolding_ = true;
                        ctrlAltDownAt_ = std::chrono::steady_clock::now();
                        assistant_.BeginHoldDictation();
                        EnsureFastTimer();
                        Tick();
                    }
                } else if (ctrlWinHolding_) {
                    auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - ctrlAltDownAt_).count();
                    ctrlWinHolding_ = false;
                    assistant_.StopAudioCaptureAndRun(extraKey || heldMs < 300);
                    EnsureFastTimer();
                    Tick();
                }

                bool activeNow = (store_.GetSettings().posMode == 0) && CheckBrowserDodgeActive();
                bool fsNow = sensors_.GetSnapshot().fullscreenAppActive;
                if (fsNow != lastFgFsActive_ ||
                    std::fabs(ComputeTargetDodgeDip() - dodgeSpring_.target) > 1.0f || activeNow != browserTucked_) {
                    EnsureFastTimer();
                    Tick();
                }
                return 0;
            }
            if (wp == TIMER_ANIM || wp == TIMER_IDLE || wp == TIMER_AMBIENT) Tick();
            return 0;

        case WM_APP + 220:
            EnsureFastTimer();
            Tick();
            return 0;

        case WM_APP + 221: {
            std::unique_ptr<std::wstring> txt(reinterpret_cast<std::wstring*>(lp));
            if (txt && !txt->empty()) {
                store_.CopyTextToClipboard(hwnd_, *txt);
                store_.AddClipText(*txt);
                ShowToast(L"OCR copied (" + std::to_wstring(txt->size()) + L" chars)");
            } else {
                ShowToast(L"No text found in image");
            }
            Tick();
            return 0;
        }

        case WM_TOAST_WATCH: {
            CapturedToastNotif latest{};
            int unread = 0;
            if (toastWatcher_.PopLatest(latest, unread) && store_.GetSettings().enableNotifications) {
                activeNotif_ = std::move(latest);
                notifUnreadCount_ = unread;
                notifBannerRemaining_ = 5.5f;
                notifBannerAlpha_ = 1.0f;
                EnsureFastTimer();
                Tick();
            }
            return 0;
        }

        case WM_HOTKEY: {
            if (wp == HOTKEY_TOGGLE || wp == HOTKEY_TOGGLE_SHORT) {
                SetExpanded(!expanded_);
                Tick();
            } else if (wp == HOTKEY_MIC_MUTE) {
                bool muted = media_.ToggleMicMute();
                micToast_ = 1.8f;
                ShowToast(muted ? L"Microphone Muted" : L"Microphone Live");
                Tick();
            } else if (wp == HOTKEY_DESKTOP_ICONS) {
                auto s = store_.GetSettings();
                s.showDesktopIcons = !s.showDesktopIcons;
                store_.UpdateSettings(s);
                SetDesktopIconsVisible(s.showDesktopIcons);
                ShowToast(s.showDesktopIcons ? L"Desktop Icons: ON" : L"Desktop Icons: OFF");
                Tick();
            } else if (wp == HOTKEY_VOICE_ASK) {
                assistant_.ToggleVoiceAsk();
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_DICTATE || wp == HOTKEY_DICTATE_SHORT) {
                assistant_.ToggleDictation();
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_POINT_ASK || wp == HOTKEY_POINT_SHORT) {
                POINT pt{};
                GetCursorPos(&pt);
                assistant_.TriggerPointAndAsk(pt);
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_RED_PEN) {
                assistant_.TriggerRedPenCheck();
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_PANIC_STOP) {
                assistant_.StopAll();
                if (expanded_) SetExpanded(false);
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_RESET_POS) {
                ResetIslandPosition();
            } else if (wp == HOTKEY_STEALTH) {
                auto s = store_.GetSettings();
                s.stealthMode = !s.stealthMode;
                store_.UpdateSettings(s);
                ApplyStealthAndWindowFlags();
                ShowToast(s.stealthMode ? L"Stealth Capture Hide: ON" : L"Stealth Capture Hide: OFF");
                Tick();
            } else if (wp == HOTKEY_CLICKTHRU) {
                auto s = store_.GetSettings();
                s.clickThrough = !s.clickThrough;
                store_.UpdateSettings(s);
                ApplyStealthAndWindowFlags();
                ShowToast(s.clickThrough ? L"Click-Through: ON (Alt+Shift+C to exit)" : L"Click-Through: OFF");
                Tick();
            } else if (wp == HOTKEY_COPILOT_ASK) {
                SwitchTab(IslandTab::AI);
                aiSubTab_ = 1;
                SetExpanded(true);
                assistant_.TriggerCopilotScreenAsk();
                EnsureFastTimer();
                Tick();
            } else if (wp == HOTKEY_OCR_SNIP) {
                if (expanded_) SetExpanded(false);
                assistant_.RunOcrSnipAndCopy();
                EnsureFastTimer();
                Tick();
            }
            return 0;
        }

        case WM_CLIPBOARDUPDATE:
            store_.OnClipboardChanged(hwnd_);
            return 0;

        case WM_LBUTTONDOWN: {
            float x = static_cast<float>(GET_X_LPARAM(lp)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lp)) / dpiScale_;
            auto hz = renderer_.HitTest(x, y);
            if (hz.action != HitAction::None && store_.GetSettings().enablePressFeedback) {
                pressSpring_.val = 0.85f;
                pressSpring_.target = 0.0f;
                renderer_.TriggerPressFeedback(hz.rect);
                EnsureFastTimer();
            }
            if (editMode_ != 0 && hz.action != HitAction::EditTodoStart && hz.action != HitAction::EditNoteStart &&
                hz.action != HitAction::PasteNoteFromClip && hz.action != HitAction::AiStartEdit) {
                ExitEditMode(true);
            }
            bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool altDown  = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if ((!expanded_ && (ctrlDown || altDown)) || (ctrlDown && altDown)) {
                ResetIslandPosition();
                return 0;
            }
            if (hz.action == HitAction::VolumeBar || hz.action == HitAction::MediaSeek) {
                draggingAction_ = hz.action;
                draggingRect_ = hz.rect;
                SetCapture(hwnd_);
                ApplyScrub(hz.action, hz.rect, x);
                Tick();
            } else if (hz.action == HitAction::ShelfStartDrag) {
                draggingAction_ = HitAction::ShelfStartDrag;
                draggingPayload_ = hz.payload;
                dragStartPx_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                shelfDragTriggered_ = false;
                SetCapture(hwnd_);
            } else if (!expanded_ && hz.action != HitAction::None) {
                draggingIsland_ = true;
                islandDragMoved_ = false;
                dragPendingHit_ = hz;
                GetCursorPos(&dragStartScreenPx_);
                dragStartOffsetDip_ = browserOffsetDip_;
                SetCapture(hwnd_);
            } else if (hz.action != HitAction::None) {
                HandleHit(hz, x);
                Tick();
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (draggingIsland_) {
                POINT pt{};
                GetCursorPos(&pt);
                int dx = pt.x - dragStartScreenPx_.x;
                int dy = pt.y - dragStartScreenPx_.y;
                if (!islandDragMoved_ && (std::abs(dx) > 5 || std::abs(dy) > 5)) {
                    islandDragMoved_ = true;
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                }
                if (islandDragMoved_) {
                    auto sCur = store_.GetSettings();
                    float base = (sCur.posMode == 2 || sCur.posMode == 6) ? maxDodgeDip_
                               : ((sCur.posMode == 3 || sCur.posMode == 4) ? -maxDodgeDip_ : 0.0f);
                    float monDipW = static_cast<float>(monRight_ - monLeft_) / dpiScale_;
                    float halfW = std::max(110.0f, collapsedWSpring_.val * 0.5f);
                    float maxTravel = std::max(0.0f, monDipW * 0.5f - halfW - 10.0f);
                    browserOffsetDip_ = std::clamp(dragStartOffsetDip_ + static_cast<float>(dx) / dpiScale_,
                                                   -maxTravel - base, maxTravel - base);
                    dodgeSpring_.Snap(base + browserOffsetDip_);
                    Tick();
                }
            } else if (draggingAction_ == HitAction::VolumeBar || draggingAction_ == HitAction::MediaSeek) {
                float x = static_cast<float>(GET_X_LPARAM(lp)) / dpiScale_;
                ApplyScrub(draggingAction_, draggingRect_, x);
                Tick();
            } else if (draggingAction_ == HitAction::ShelfStartDrag && !shelfDragTriggered_) {
                int dx = GET_X_LPARAM(lp) - dragStartPx_.x;
                int dy = GET_Y_LPARAM(lp) - dragStartPx_.y;
                if (dx * dx + dy * dy > 36) {
                    shelfDragTriggered_ = true;
                    ReleaseCapture();
                    draggingAction_ = HitAction::None;
                    auto sh = store_.GetShelf();
                    if (static_cast<size_t>(draggingPayload_) < sh.size()) {
                        WorkspaceStore::StartShelfFileDrag(sh[draggingPayload_].path);
                    }
                }
            } else if (!fastTimerActive_) {
                EnsureFastTimer();
                Tick();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            pressSpring_.target = 0.0f;
            if (draggingIsland_) {
                bool wasDragged = islandDragMoved_;
                HitZone pending = dragPendingHit_;
                dragPendingHit_ = {};
                draggingIsland_ = false;
                islandDragMoved_ = false;
                ReleaseCapture();
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                if (wasDragged) {
                    hoverStart_ = std::chrono::steady_clock::now();
                    lastDragEnd_ = hoverStart_;
                } else if (!expanded_ && pending.action != HitAction::None) {
                    HandleHit(pending, static_cast<float>(GET_X_LPARAM(lp)) / dpiScale_);
                    Tick();
                }
            }
            if (draggingAction_ != HitAction::None) {
                ReleaseCapture();
                draggingAction_ = HitAction::None;
            }
            EnsureFastTimer();
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (draggingIsland_) {
                draggingIsland_ = false;
                islandDragMoved_ = false;
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            if (draggingAction_ != HitAction::None) {
                draggingAction_ = HitAction::None;
            }
            return 0;
        }

        case WM_XBUTTONDOWN:
            ResetIslandPosition();
            return 0;

        case WM_MBUTTONDOWN:
            if (wp & MK_CONTROL) {
                ResetIslandPosition();
            } else if (!expanded_) {
                media_.PlayPause();
                EnsureFastTimer();
                Tick();
            }
            return 0;

        case WM_RBUTTONUP:
            ShowTrayMenu();
            return 0;

        case WM_MOUSEWHEEL: {
            short delta = GET_WHEEL_DELTA_WPARAM(wp);
            WORD keys = GET_KEYSTATE_WPARAM(wp);
            if (!expanded_) {
                auto sWheel = store_.GetSettings();
                hoverStart_ = std::chrono::steady_clock::now();
                if (keys & MK_SHIFT) {
                    brightnessPct_ = brightness_.Adjust(delta > 0 ? 5 : -5, activeMonitor_);
                    brightnessToast_ = 2.4f;
                    scrollOverlayIsBright_ = true;
                } else if (keys & MK_CONTROL) {
                    if (delta > 0) media_.Next();
                    else media_.Previous();
                } else if (sWheel.volumeSliderInPill) {
                    float step = 0.04f * (static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA));
                    media_.AdjustMasterVolume(step);
                    volumeToast_ = 2.4f;
                    scrollOverlayIsBright_ = false;
                }
                EnsureFastTimer();
            } else {
                int next = static_cast<int>(activeTab_) + (delta < 0 ? 1 : -1);
                if (next < 0) next = static_cast<int>(IslandTab::Count) - 1;
                if (next >= static_cast<int>(IslandTab::Count)) next = 0;
                SwitchTab(static_cast<IslandTab>(next));
            }
            Tick();
            return 0;
        }

        case WM_MOUSEHWHEEL: {
            short delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (!expanded_) {
                if (delta > 0) media_.Next();
                else media_.Previous();
                EnsureFastTimer();
                Tick();
            }
            return 0;
        }

        case WM_CHAR:
            if (editMode_ != 0) {
                wchar_t ch = static_cast<wchar_t>(wp);
                if (ch == L'\r') {
                    ExitEditMode(true);
                    Tick();
                } else if (ch == 0x16) { // Ctrl+V
                    auto clips = store_.GetClipboardHistory();
                    if (!clips.empty()) {
                        editBuffer_ += clips[0].text;
                        if (editBuffer_.size() > 300) editBuffer_.resize(300);
                        Tick();
                    }
                } else if (ch == L'\b') {
                    if (!editBuffer_.empty()) editBuffer_.pop_back();
                    Tick();
                } else if (ch >= 0x20 && editBuffer_.size() < 280) {
                    editBuffer_ += ch;
                    Tick();
                }
                return 0;
            }
            break;

        case WM_KEYDOWN:
            if (editMode_ != 0) {
                if (wp == VK_ESCAPE) {
                    ExitEditMode(false);
                    Tick();
                }
                return 0;
            }
            if (wp == VK_ESCAPE) {
                if (overlay_.HasActiveVisuals()) overlay_.ClearAnnotations();
                if (expanded_) SetExpanded(false);
            }
            else if (wp == VK_LEFT && expanded_) {
                int prev = static_cast<int>(activeTab_) - 1;
                if (prev < 0) prev = static_cast<int>(IslandTab::Count) - 1;
                SwitchTab(static_cast<IslandTab>(prev));
            } else if (wp == VK_RIGHT && expanded_) {
                SwitchTab(static_cast<IslandTab>((static_cast<int>(activeTab_) + 1) % static_cast<int>(IslandTab::Count)));
            }
            return 0;

        case WM_WALLPAPER_ACCENT:
            if (lp == 1) {
                wallpaperAccent_ = D2D1::ColorF(
                    ((wp >> 16) & 0xFF) / 255.0f,
                    ((wp >> 8) & 0xFF) / 255.0f,
                    (wp & 0xFF) / 255.0f,
                    1.0f);
                hasWallpaperAccent_ = true;
                Tick();
            }
            return 0;

        case WM_SETTINGCHANGE:
            if (wp == SPI_SETDESKWALLPAPER) RefreshWallpaperAccentAsync();
            return 0;

        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            PositionWindowOnMonitor(store_.GetSettings().monitorIndex);
            renderer_.ResizeDpi(dpiScale_);
            Tick();
            return 0;

        case WM_TRAYICON:
            if (lp == WM_LBUTTONDBLCLK) SetExpanded(!expanded_);
            else if (lp == WM_RBUTTONUP) ShowTrayMenu();
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case CMD_TRAY_OPEN: SetExpanded(!expanded_); break;
                case CMD_TRAY_THEME: {
                    auto s = store_.GetSettings();
                    s.themeIndex = (s.themeIndex + 1) % 11;
                    store_.UpdateSettings(s);
                    Tick();
                    break;
                }
                case CMD_TRAY_SHAPE: {
                    auto s = store_.GetSettings();
                    s.dockedNotch = !s.dockedNotch;
                    store_.UpdateSettings(s);
                    Tick();
                    break;
                }
                case CMD_TRAY_POS: {
                    auto s = store_.GetSettings();
                    s.posMode = (s.posMode + 1) % 3;
                    browserOffsetDip_ = 0.0f;
                    store_.UpdateSettings(s);
                    EnsureFastTimer();
                    Tick();
                    break;
                }
                case CMD_TRAY_RESET_POS:
                    ResetIslandPosition();
                    break;
                case CMD_TRAY_STEALTH: {
                    auto s = store_.GetSettings();
                    s.stealthMode = !s.stealthMode;
                    store_.UpdateSettings(s);
                    ApplyStealthAndWindowFlags();
                    ShowToast(s.stealthMode ? L"Stealth Capture Hide: ON" : L"Stealth Capture Hide: OFF");
                    Tick();
                    break;
                }
                case CMD_TRAY_CLICKTHRU: {
                    auto s = store_.GetSettings();
                    s.clickThrough = !s.clickThrough;
                    store_.UpdateSettings(s);
                    ApplyStealthAndWindowFlags();
                    ShowToast(s.clickThrough ? L"Click-Through: ON" : L"Click-Through: OFF");
                    Tick();
                    break;
                }
                case CMD_TRAY_COPILOT:
                    SwitchTab(IslandTab::AI);
                    aiSubTab_ = 1;
                    SetExpanded(true);
                    if (!assistant_.GetSnapshot().copilot.active) assistant_.ToggleLiveCopilot();
                    EnsureFastTimer();
                    Tick();
                    break;
                case CMD_TRAY_MIC: {
                    bool muted = media_.ToggleMicMute();
                    micToast_ = 1.8f;
                    ShowToast(muted ? L"Microphone Muted" : L"Microphone Live");
                    Tick();
                    break;
                }
                case CMD_TRAY_AUTOSTART: {
                    auto s = store_.GetSettings();
                    s.launchAtLogin = !s.launchAtLogin;
                    store_.UpdateSettings(s);
                    SyncAutostartRegistry(s.launchAtLogin, true);
                    break;
                }
                case CMD_TRAY_QUIT:
                    DestroyWindow(hwnd_);
                    break;
            }
            return 0;

        case WM_DESTROY:
            uia_.Shutdown();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
