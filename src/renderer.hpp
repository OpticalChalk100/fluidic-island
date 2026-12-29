#pragma once
#include "common.hpp"
#include "assistant_engine.hpp"
#include <unordered_map>

enum class HitAction {
    None = 0,
    SelectTab,
    ToggleExpand,
    MediaPrev,
    MediaPlayPause,
    MediaNext,
    MediaMute,
    MediaSeek,
    VolumeBar,
    MicToggle,
    CycleOutput,
    ToggleLyrics,
    ToggleMirror,
    QuickAction, // payload: 0=Explorer, 1=Settings, 2=Sound, 3=Snip
    ToggleTodo,  // payload: index
    DeleteTodo,  // payload: index
    AddTodoFromClip,
    EditTodoStart,
    EditNoteStart,
    PasteNoteFromClip,
    ShelfOpen,   // payload: index
    ShelfCopyPath,// payload: index (copies image DIB for images or path for files)
    ShelfConvert,// payload: index (PNG <-> JPG)
    ShelfExportPdf,
    ShelfRemove, // payload: index
    ShelfStartDrag, // payload: index
    ShelfPasteImg,
    ShelfFilterType, // payload: filter type index
    ShelfDragOut,    // payload: index - drag shelf item out to desktop/explorer
    ShelfTogglePhone,
    ShelfClear,
    RefreshWeather,
    SystemSubTab, // payload: 0=Telemetry, 1=Ports
    SystemPingNow,
    DevPortOpen,  // payload: port
    DevPortKill,  // payload: pid
    ClipCopy,    // payload: index
    ClipTranslate,// payload: index
    ClipClear,
    TimerPreset, // payload: seconds (0 = stopwatch)
    TimerStartPause,
    TimerReset,
    TimerAdjust, // payload: +60 or -60
    SettingTheme,
    SettingShape,
    SettingFsMode,
    SettingHover,
    SettingCompact,
    SettingWallSync,
    SettingPosMode,
    SettingMonitor,
    SettingAutostart,
    SettingCustomAccent,
    SettingPresetTheme,
    SettingPosPreset,
    SettingTooltips,
    SettingPressFeedback,
    SettingSmoothColor,
    SettingTextureCache,
    SettingSmartRedraw,
    SettingLowMemory,
    SettingEntranceAnim,
    SettingExitAnim,
    SettingPulseMusic,
    SettingVolumeViz,
    SettingNotifications,
    SettingNotifFilters,
    SettingQuickReply,
    SettingNotifGrouping,
    SettingNotifBadge,
    SettingNotifPreview,
    SettingNotifSound,
    SettingVolumeSliderPill,
    SettingAcrylic,
    SettingDesktopIcons,
    MediaShuffle, // toggle shuffle mode
    MediaRepeat,  // toggle repeat mode
    ShelfIngestVault, // ingest shelf doc into vault + syllabus deadlines
    AiSubTab,     // payload: 0=Ask, 1=Vault&Map, 2=Routines&Coach, 3=Setup
    AiStartEdit,
    AiToggleVoice,
    AiToggleDictate,
    AiPointAsk,
    AiRedPen,
    AiClearOverlay,
    AiKeepGuide,
    AiSaveRoutine,
    AiRunRoutine,    // payload: idx
    AiDeleteRoutine, // payload: idx
    AiToggleDeadline,// payload: idx
    AiAddFolder,
    AiToggleFolder,  // payload: idx
    AiRemoveFolder,  // payload: idx
    AiAddWatchFromClip,
    AiPollWatches,
    AiRemoveWatch,   // payload: idx
    AiClearWatchFlag,// payload: idx
    AiRunMorning,
    AiSkipMorning,
    AiCycleMorningMode,
    AiToggleCoach,
    AiCycleCoachTrack,
    AiCycleCoachMins,
    AiPasteKey,
    AiCycleProvider,
    AiToggleHands,
    AiToggleVoiceReply,
    AiAskFirstAccept,
    AiAskFirstDecline,
    AiRemoveGuide,    // payload: idx
    AiInstallWhisper,
    AiCopilotToggle,
    AiCopilotProfile,
    AiCopilotMic,
    AiCopilotAuto,
    AiCopilotScreenAsk,
    AiCopilotContext,
    AiCopilotScroll,   // payload: +1 or -1
    AiCopilotCopy,
    AiOcrSnip,
    ShelfOcr,          // payload: idx
    NotifActivate,
    NotifDismiss,
    SettingStealth,
    SettingClickThrough,
    SettingStealthOpacity,
    OpenUserTheme,
    RunUserPlugin      // payload: idx
};

struct HitZone {
    D2D1_RECT_F rect{};
    HitAction action = HitAction::None;
    int payload = 0;
};

struct ThemePalette {
    const wchar_t* name;
    bool isLight;
    bool isGlass;
    D2D1_COLOR_F bgTop;
    D2D1_COLOR_F bgMid;
    D2D1_COLOR_F bgBot;
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accentGlow;
    D2D1_COLOR_F borderTop;
    D2D1_COLOR_F borderBot;
    D2D1_COLOR_F specularTop;
    D2D1_COLOR_F cardBg;
    D2D1_COLOR_F cardBgHover;
    D2D1_COLOR_F cardBorder;
    D2D1_COLOR_F textPrimary;
    D2D1_COLOR_F textSecondary;
    D2D1_COLOR_F textMuted;
    D2D1_COLOR_F trackBg;
    D2D1_COLOR_F tabTrackBg;
    D2D1_COLOR_F tabActiveBg;
    D2D1_COLOR_F pillBtnBg;
    D2D1_COLOR_F pillBtnHover;
    D2D1_COLOR_F statusOk;
    D2D1_COLOR_F statusAi;
};

struct RenderModel {
    float expandProgress = 0.0f; // 0 = collapsed pill, 1 = expanded panel
    float hideProgress = 0.0f;   // 0 = visible, 1 = tucked offscreen
    float tuckProgress = 0.0f;   // 0 = normal collapsed, 1 = thin top-edge sliver
    float edgeOffsetDip = 0.0f;  // extra horizontal shift inside stage when near screen edges
    float hoverBoost = 0.0f;     // 0..1 subtle hover lift on collapsed notch
    float pressAmount = 0.0f;    // 0..1 micro-tactile click press
    float collapsedW = 244.0f;   // spring-interpolated collapsed width
    float collapsedH = 34.0f;    // spring-interpolated collapsed height
    float volumeVisual = 0.5f;   // spring-interpolated volume bar value
    float brightnessVisual = 75.0f; // spring-interpolated brightness bar value
    float volumeToast = 0.0f;    // >0 shows temporary volume pill
    float brightnessToast = 0.0f;// >0 shows temporary brightness pill
    float scrollOverlayAlpha = 0.0f; // smooth 0..1 cross-fade for thick scroll overlay
    bool scrollOverlayIsBright = false;
    int brightnessPercent = 75;
    float micToast = 0.0f;       // >0 shows temporary mic mute pill
    float btToast = 0.0f;        // >0 shows temporary bluetooth live activity
    std::wstring btToastText;
    float dragHover = 0.0f;      // >0 highlights shelf drop
    bool isStripMode = false;    // true when fullscreen + fsMode == 1
    IslandTab activeTab = IslandTab::Now;
    float tabPillPos = 0.0f;     // spring-interpolated 0..6 tab pill index
    float tabSlideOffset = 0.0f; // horizontal spring slide offset for tab content
    float tabFadeAlpha = 1.0f;
    float dtSec = 0.016f;        // frame delta for smooth color interpolation
    D2D1_POINT_2F mousePos{-100.0f, -100.0f};
    double animTimeSec = 0.0;

    MediaInfo media;
    bool showLyrics = false;
    std::vector<LyricLine> lyrics;
    bool lyricsLoading = false;

    bool mirrorActive = false;
    const std::vector<uint8_t>* mirrorBgra = nullptr;
    int mirrorW = 0;
    int mirrorH = 0;
    uint64_t mirrorVer = 0;

    bool phoneShareActive = false;
    std::wstring phoneShareUrl;
    std::vector<uint8_t> qrModules;
    int qrSize = 0;

    int editMode = 0; // 0=none, 1=todo, 2=note
    std::wstring editBuffer;

    int systemSubTab = 0; // 0=Telemetry, 1=Dev Ports & Ping
    WeatherInfo weather;
    bool hasWallpaperAccent = false;
    D2D1_COLOR_F wallpaperAccent{0.35f, 0.80f, 1.00f, 1.0f};
    bool hasFluidicWallTheme = false;
    int pulseWallStyle = -1;
    D2D1_COLOR_F pulseWallPrim{0.22f, 0.78f, 0.98f, 1.0f};
    D2D1_COLOR_F pulseWallSec{0.42f, 0.56f, 0.98f, 1.0f};
    bool liveThemeSynced = false;
    bool liveThemePlaying = false;
    bool liveThemeLiquidGlass = false;
    bool hasSyncedWaves = false;
    float syncedSpectrum[6]{};
    float syncedBeat = 0.0f;
    float syncedAudioBlend = 0.0f;

    // Three-layer theme blending (synced with FluidicWall taskbar)
    bool dockFollowVideo = true;              // sample video frame colors when playing
    float songBlend = 0.0f;                   // 0..1 song cover color influence
    float audioBlend = 0.0f;                  // 0..1 audio/visualizer influence
    float screenBlend = 0.0f;                 // 0..1 screen/video frame influence
    D2D1_COLOR_F adaptiveAccent{0.35f, 0.80f, 1.00f, 1.0f};   // wallpaper primary
    D2D1_COLOR_F adaptiveSecondary{0.42f, 0.56f, 0.98f, 1.0f};// wallpaper secondary
    D2D1_COLOR_F songPrimary{0.35f, 0.80f, 1.00f, 1.0f};      // song cover primary
    D2D1_COLOR_F songSecondary{0.42f, 0.56f, 0.98f, 1.0f};    // song cover secondary
    D2D1_COLOR_F screenPalA{0.35f, 0.80f, 1.00f, 1.0f};       // screen/video frame primary
    D2D1_COLOR_F screenPalB{0.42f, 0.56f, 0.98f, 1.0f};       // screen/video frame secondary

    SystemStats stats;
    std::vector<ShelfItem> shelf;
    std::vector<ClipEntry> clips;
    std::vector<TodoItem> todos;
    std::wstring quickNote;
    TimerState timer;
    AppSettings settings;
    int monitorCount = 1;
    std::wstring statusToast;
    float statusToastAlpha = 0.0f;

    // Live Windows Toast Notifications (UserNotificationListener)
    CapturedToastNotif activeNotif;
    int notifUnreadCount = 0;
    float notifBannerAlpha = 0.0f;

    // User Theme & Plugins (%LOCALAPPDATA%\FluidicIsland\theme.json + plugins\*.json)
    bool userThemeEnabled = false;
    D2D1_COLOR_F userAccentColor{};
    bool hasUserAccent = false;
    struct IslandPluginEntry { std::wstring id; std::wstring title; std::wstring cmd; std::wstring args; };
    std::vector<IslandPluginEntry> userPlugins;

    // AI / Vault / Screen Brain state
    int aiSubTab = 0;
    AssistantSnapshot aiState;
    std::vector<VaultFolder> vaultFolders;
    std::vector<CourseDeadline> vaultDeadlines;
    std::vector<ConstellationNode> constellation;
    std::vector<SavedRoutine> routines;
    std::vector<FadingGuide> guides;
    std::vector<PageWatch> watches;
    std::vector<DiaryEntry> diary;
    MorningConfig morning;
    bool morningBannerActive = false;
    float morningCountdownSec = 0.0f;
    bool whisperAvailable = false;
    bool whisperDownloading = false;
};

class IslandRenderer {
public:
    static constexpr int STAGE_W = 680;
    static constexpr int STAGE_H = 330;

    IslandRenderer();
    ~IslandRenderer();

    bool Init(HWND hwnd, float dpiScale);
    void ResizeDpi(float dpiScale);
    void Render(const RenderModel& model);

    HitZone HitTest(float xDip, float yDip) const;
    D2D1_RECT_F GetCurrentBounds() const { return currentBounds_; }
    const std::vector<HitZone>& GetHits() const { return hits_; }

    // Tooltip system
    void ShowTooltip(const std::wstring& text, const D2D1_RECT_F& rect);
    void HideTooltip();
    void UpdateTooltip(float dt);

    // Press feedback
    void TriggerPressFeedback(const D2D1_RECT_F& rect);
    void UpdatePressFeedback(float dt);

private:
    bool CreateDeviceResources();
    void UpdateAlbumArt(const MediaInfo& media);
    void UpdateMirrorBitmap(const RenderModel& m);
    void DrawCollapsed(const RenderModel& m, const D2D1_RECT_F& pill);
    void DrawTuckedSliver(const RenderModel& m, const D2D1_RECT_F& pill);
    void DrawStrip(const RenderModel& m, const D2D1_RECT_F& pill);
    void DrawWaveGlass(const RenderModel& m, const D2D1_RECT_F& box);
    void DrawExpanded(const RenderModel& m, const D2D1_RECT_F& panel);
    void DrawNowTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawMediaTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawOrbTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawSystemTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawShelfTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawClipboardTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawTimersTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawNotesTab(const RenderModel& m, const D2D1_RECT_F& body);
    void DrawAiTab(const RenderModel& m, const D2D1_RECT_F& body);

    void AddHit(const D2D1_RECT_F& r, HitAction act, int payload = 0);
    bool IsHovered(const D2D1_RECT_F& r, D2D1_POINT_2F pt) const;
    ThemePalette GetPalette(int themeIdx) const;
    ThemePalette ResolvePalette(const RenderModel& m) const;
    D2D1_COLOR_F EffectiveAccent(const ThemePalette& pal, const RenderModel& m) const;
    void StepSmoothTheme(const RenderModel& m);

    bool BuildNotchGeometry(const D2D1_RECT_F& box, float earR, float botR, bool closed, ComPtr<ID2D1PathGeometry>& out) const;
    void FillLinearGradientGeometry(ID2D1Geometry* geo, const D2D1_RECT_F& bounds, D2D1_COLOR_F c0, D2D1_COLOR_F c1, D2D1_COLOR_F c2);
    void DrawRoundedBitmap(ID2D1Bitmap* bmp, const D2D1_RECT_F& r, float rad);
    void DrawQrCode(const D2D1_RECT_F& r, const std::vector<uint8_t>& mods, int qrSize);

    void DrawTextStr(const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void FillRoundRect(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F col);
    void StrokeRoundRect(const D2D1_RECT_F& r, float rad, D2D1_COLOR_F col, float w = 1.0f);
    void DrawGlassCard(const D2D1_RECT_F& r, float rad, const ThemePalette& pal, bool hovered = false);
    void DrawSparkline(const D2D1_RECT_F& r, const std::vector<float>& vals, D2D1_COLOR_F col, const ThemePalette& pal);
    void DrawRing(D2D1_POINT_2F center, float radius, float thickness, float pct01, D2D1_COLOR_F fg, D2D1_COLOR_F bg);

    void DrawIconPlay(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconPause(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconPrev(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconNext(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconSpeaker(const D2D1_RECT_F& r, bool muted, D2D1_COLOR_F col);
    void DrawIconSun(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconMic(const D2D1_RECT_F& r, bool muted, D2D1_COLOR_F col);
    void DrawIconCollapse(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconBattery(const D2D1_RECT_F& r, int pct, bool charging, D2D1_COLOR_F col, D2D1_COLOR_F track);
    void DrawIconShuffle(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawIconRepeat(const D2D1_RECT_F& r, D2D1_COLOR_F col);
    void DrawTabGlyph(int tabIdx, const D2D1_RECT_F& r, D2D1_COLOR_F col);

    HWND hwnd_ = nullptr;
    float dpiScale_ = 1.0f;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int physW_ = 0;
    int physH_ = 0;

    ComPtr<ID2D1Factory> d2dFactory_;
    ComPtr<ID2D1DCRenderTarget> dc_;

    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteTextFormat> fmtTitle_;
    ComPtr<IDWriteTextFormat> fmtBody_;
    ComPtr<IDWriteTextFormat> fmtSmall_;
    ComPtr<IDWriteTextFormat> fmtClock_;
    ComPtr<IDWriteTextFormat> fmtCenter_;
    ComPtr<IDWriteTextFormat> fmtCenterBold_;
    ComPtr<IDWriteTextFormat> fmtMicro_;

    ComPtr<IWICImagingFactory> wic_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1Layer> clipLayer_;
    ComPtr<ID2D1Layer> contentLayer_;

    mutable bool hasSmoothPal_ = false;
    // Cached wave-glass gradient resources, recreated only when the glass box
    // size changes (not every frame) to avoid D2D resource churn on the
    // software render target. This keeps the island waves in sync with the
    // taskbar without the per-frame lag.
    struct WaveRibbonCache {
        ComPtr<ID2D1GradientStopCollection> stops;
        ComPtr<ID2D1LinearGradientBrush> brush;
        D2D1_RECT_F box{};
        D2D1_COLOR_F colL{};
        D2D1_COLOR_F colR{};
        float fillAlpha = 0.0f;
        bool ready = false;
    };
    WaveRibbonCache waveCache_[3];
    mutable ThemePalette smoothPal_{};
    mutable D2D1_COLOR_F smoothAccent_{0.35f, 0.80f, 1.00f, 1.0f};
    mutable float eqBars_[6] = {0.2f, 0.4f, 0.3f, 0.5f, 0.25f, 0.35f};
    mutable float smoothWaveSpec_[6]{};
    mutable float smoothWaveBeat_ = 0.0f;
    mutable float smoothWaveMix_ = 0.0f;

    uint64_t cachedArtVer_ = 0;
    ComPtr<ID2D1Bitmap> albumArt_;
    D2D1_COLOR_F artAccent_{0.35f, 0.78f, 0.98f, 1.0f};
    bool hasArtAccent_ = false;

    uint64_t cachedMirrorVer_ = 0;
    int mirrorBmpW_ = 0;
    int mirrorBmpH_ = 0;
    ComPtr<ID2D1Bitmap> mirrorBmp_;

    std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> shelfThumbs_;
    ID2D1Bitmap* GetShelfThumbBitmap(const std::wstring& path);

    std::vector<HitZone> hits_;
    D2D1_RECT_F currentBounds_{};

    // Tooltip system
    struct TooltipInfo {
        std::wstring text;
        D2D1_RECT_F rect{};
        float alpha = 0.0f;
        std::chrono::steady_clock::time_point showTime{};
        bool visible = false;
    };
    TooltipInfo tooltip_;
    HitAction lastHoverAction_ = HitAction::None;
    int lastHoverPayload_ = 0;

    // Press feedback
    struct PressFeedbackInfo {
        D2D1_RECT_F rect{};
        float progress = 0.0f;
        bool active = false;
    };
    PressFeedbackInfo pressFeedback_;
};
