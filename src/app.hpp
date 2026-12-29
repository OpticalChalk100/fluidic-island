#pragma once
#include "common.hpp"
#include "media.hpp"
#include "sensors.hpp"
#include "clipboard_shelf.hpp"
#include "renderer.hpp"
#include "extras.hpp"
#include "uia_provider.hpp"
#include "knowledge_vault.hpp"
#include "screen_overlay.hpp"
#include "assistant_engine.hpp"

class FluidicIslandApp {
public:
    FluidicIslandApp();
    ~FluidicIslandApp();

    bool Init(HINSTANCE hInst);
    int Run();

    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void PositionWindowOnMonitor(int monitorIdx);
    void Tick();
    void HandleHit(const HitZone& hz, float xDip);
    void ApplyScrub(HitAction act, const D2D1_RECT_F& r, float xDip);

private:
    void ShowToast(const std::wstring& msg);
    void ShowNotify(const std::wstring& msg);
    void SyncAutostartRegistry(bool enable, bool force = false);
    void InitTrayIcon();
    void RemoveTrayIcon();
    void ShowTrayMenu();
    void SetExpanded(bool expand);
    void SwitchTab(IslandTab tab);
    void EnterEditMode(int mode);
    void ExitEditMode(bool commit);
    void EnsureFastTimer();

public:
    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    float dpiScale_ = 1.0f;
    HMONITOR activeMonitor_ = nullptr;
    int monitorCount_ = 1;

    MediaController media_;
    SensorMonitor sensors_;
    WorkspaceStore store_;
    IslandRenderer renderer_;
    BrightnessController brightness_;
    LyricsClient lyrics_;
    PhoneShareServer phoneShare_;
    CameraMirror mirror_;
    WeatherMonitor weather_;
    KnowledgeVault vault_;
    ScreenOverlay overlay_;
    AssistantEngine assistant_;
    ToastNotificationWatcher toastWatcher_;
    ShelfDropTarget* dropTarget_ = nullptr;

    Spring expandSpring_;
    Spring hideSpring_;
    Spring tuckSpring_;
    Spring hoverSpring_;
    Spring dodgeSpring_;
    Spring collapsedWSpring_;
    Spring collapsedHSpring_;
    Spring tabSlideSpring_;
    Spring tabContentSlide_;
    Spring pressSpring_;
    Spring volumeBarSpring_;
    Spring brightBarSpring_;
    bool expanded_ = false;
    bool userWantsVisible_ = false; // user manually opened the island; overrides auto-hide
    bool timerPeriodActive_ = false;
    bool fastTimerBattery_ = false;

    double smoothPosSec_ = 0.0;
    double lastRawPosSec_ = -1.0;
    std::wstring lastTrackKey_;

    int baseX_ = 0;
    int baseY_ = 0;
    int baseBotY_ = 0;
    int monLeft_ = 0;
    int monRight_ = 1920;
    int physW_ = 680;
    int currentWinX_ = 0;
    int currentWinY_ = 0;
    float maxDodgeDip_ = 0.0f;
    HWND lastFgHwnd_ = nullptr;
    bool lastFgBrowserMax_ = false;
    std::chrono::steady_clock::time_point lastFgCheck_{};
    bool browserTucked_ = false;
    bool browserPeekRevealed_ = false;
    std::chrono::steady_clock::time_point peekLeaveStart_{};
    float browserOffsetDip_ = 0.0f;
    bool draggingIsland_ = false;
    bool islandDragMoved_ = false;
    POINT dragStartScreenPx_{};
    float dragStartOffsetDip_ = 0.0f;
    std::chrono::steady_clock::time_point lastDragEnd_{};
    HitZone dragPendingHit_{};

    bool CheckBrowserDodgeActive();
    float ComputeTargetDodgeDip();
    void ResetIslandPosition();

    WorkspaceStore& GetStore() { return store_; }
    void RegisterContextMenu();
    void UnregisterContextMenu();
    void AddShelfFile(const std::wstring& file);
    IslandTab activeTab_ = IslandTab::Now;
    float tabFadeAlpha_ = 1.0f;
    TimerState timer_;

    float volumeToast_ = 0.0f;
    float brightnessToast_ = 0.0f;
    float scrollOverlayAlpha_ = 0.0f;
    bool scrollOverlayIsBright_ = false;
    int brightnessPct_ = 75;
    float micToast_ = 0.0f;
    float btToast_ = 0.0f;
    std::wstring btToastText_;
    std::vector<BluetoothDeviceBattery> prevBt_;
    bool btInit_ = false;

    bool showLyrics_ = false;
    bool mirrorActive_ = false;
    std::vector<uint8_t> mirrorFrameBuf_;
    int mirrorW_ = 0;
    int mirrorH_ = 0;
    uint64_t mirrorVer_ = 0;

    int editMode_ = 0;
    std::wstring editBuffer_;

    int systemSubTab_ = 0;
    int aiSubTab_ = 0;
    bool morningBannerActive_ = false;
    bool morningOfferDone_ = false;
    float morningCountdownSec_ = 0.0f;
    std::chrono::steady_clock::time_point lastWatchPoll_{};
    bool watchPollBusy_ = false;
    bool ctrlAltDown_ = false;
    bool ctrlAltCancel_ = false;
    bool ctrlAltHolding_ = false;
    bool ctrlWinHolding_ = false;
    std::chrono::steady_clock::time_point ctrlAltDownAt_{};
    bool hasWallpaperAccent_ = false;
    D2D1_COLOR_F wallpaperAccent_{0.35f, 0.80f, 1.00f, 1.0f};
    bool hasFluidicWallTheme_ = false;
    int pulseWallStyle_ = -1;
    D2D1_COLOR_F pulseWallPrim_{0.22f, 0.78f, 0.98f, 1.0f};
    D2D1_COLOR_F pulseWallSec_{0.42f, 0.56f, 0.98f, 1.0f};
    bool liveThemeSynced_ = false;
    bool liveThemePlaying_ = false;
    bool liveThemeLiquidGlass_ = false;
    bool hasSyncedWaveTelemetry_ = false;
    float syncedSpectrum_[6]{};
    float syncedBeat_ = 0.0f;
    float syncedAudioBlend_ = 0.0f;
    HANDLE waveSyncMap_ = nullptr;
    const void* waveSyncView_ = nullptr;
    FILETIME lastPwMtime_{};
    FILETIME lastLiveThemeMtime_{};
    std::chrono::steady_clock::time_point lastPwCheck_{};
    void RefreshWallpaperAccentAsync();
    void RefreshFluidicWallTheme();
    void ApplyStealthAndWindowFlags();
    void RefreshUserThemeAndPlugins();

    CapturedToastNotif activeNotif_{};
    int notifUnreadCount_ = 0;
    float notifBannerAlpha_ = 0.0f;
    float notifBannerRemaining_ = 0.0f;

    struct UserThemeCfg {
        bool enabled = false;
        bool hasAccent = false;
        D2D1_COLOR_F accent{};
        FILETIME themeMtime{};
        std::chrono::steady_clock::time_point lastCheck{};
    } userTheme_;
    std::vector<RenderModel::IslandPluginEntry> userPlugins_;

    HitAction draggingAction_ = HitAction::None;
    D2D1_RECT_F draggingRect_{};
    int draggingPayload_ = 0;
    POINT dragStartPx_{};
    bool shelfDragTriggered_ = false;

    float dragHover_ = 0.0f;
    std::wstring statusToast_;
    float statusToastAlpha_ = 0.0f;
    D2D1_POINT_2F mouseDip_{-100.0f, -100.0f};
    std::chrono::steady_clock::time_point hoverStart_{};
    std::chrono::steady_clock::time_point leaveStart_{};
    bool insideBounds_ = false;
    bool prevMouseDownOutside_ = false;
    bool lastFgFsActive_ = false;
    std::chrono::steady_clock::time_point lastFrame_{};
    double animTimeSec_ = 0.0;

    bool fastTimerActive_ = false;
    bool ambientTimerActive_ = false;
    bool ambientTimerBat_ = false;
    UINT msgTaskbarCreated_ = 0;
    NOTIFYICONDATAW nid_{};
    HICON trayIcon_ = nullptr;
    bool trayAdded_ = false;
    fluidic_uia::UiaHost uia_;
};
