#pragma once
#include "common.hpp"
#include <mmsystem.h>
#include "knowledge_vault.hpp"
#include "screen_overlay.hpp"
#include "nus_whisper.hpp"
#include <functional>

enum class AiProvider : int {
    Gemini = 0,
    OpenAI = 1,
    Anthropic = 2,
    OllamaLocal = 3
};

enum class AssistantPhase : int {
    Idle = 0,
    Listening = 1,
    Dictating = 2,
    Thinking = 3,
    HandsWorking = 4,
    AskFirst = 5,
    Speaking = 6
};

struct HandsStep {
    std::wstring kind; // open, click, type, key, wait
    std::wstring arg1;
    std::wstring arg2;
    int xPx = 0;
    int yPx = 0;
};

struct AskFirstPrompt {
    bool active = false;
    std::wstring title;
    std::wstring reason;
};

struct CoachState {
    bool active = false;
    int trackIdx = 0; // 0=Pitch, 1=Interview, 2=Storytelling, 3=Everyday
    int durationMin = 3;
    double remainingSec = 180.0;
    std::wstring lastStrength;
    std::wstring lastTip;
};

struct AssistantSnapshot {
    AssistantPhase phase = AssistantPhase::Idle;
    AiProvider provider = AiProvider::Gemini;
    std::wstring modelName;
    bool hasKey = false;
    bool handsEnabled = false;
    bool voiceReply = true;
    float voiceLevel = 0.0f;
    std::wstring lastPrompt;
    std::wstring lastReply;
    std::wstring lastAction;
    AskFirstPrompt askFirst;
    CoachState coach;
};

struct AssistantCallbacks {
    std::function<void(const std::wstring&)> showToast;
    std::function<void(int tabIndex)> switchTab;
    std::function<void(double minutes)> startTimer;
    std::function<void()> toggleMicMute;
    std::function<void(float deltaVol)> adjustVolume;
    std::function<void(bool mute)> setMute;
    std::function<void()> mediaPlayPause;
    std::function<void()> mediaNext;
    std::function<void()> mediaPrev;
    std::function<void(int deltaPct)> adjustBrightness;
    std::function<void()> addTodoFromText;
    std::function<void(const std::wstring&)> notifyUi; // PostMessage / wake UI
    std::function<POINT()> getIslandAnchorPx;
};

class AssistantEngine {
public:
    AssistantEngine();
    ~AssistantEngine();

    void Init(HWND notifyHwnd, KnowledgeVault* vault, ScreenOverlay* overlay, AssistantCallbacks cb);
    void Shutdown();

    // Config & DPAPI key store
    void SetConfig(AiProvider provider, const std::wstring& modelName, const std::wstring& apiKey);
    bool ImportKeyFromClipboard(HWND hwnd);
    void SetHandsEnabled(bool on);
    void SetVoiceReply(bool on);
    void CycleProvider();

    // Voice & Dictation (powered by Nus whisper.cpp engine + cloud fallback)
    void ToggleVoiceAsk();
    void BeginHoldVoiceAsk();
    void BeginHoldDictation();
    void ToggleDictation();
    void StopAudioCaptureAndRun(bool cancel = false);
    bool IsCapturing() const;
    bool IsWhisperAvailable() const { return whisper_.IsAvailable(); }
    bool IsWhisperDownloading() const { return whisper_.IsDownloading(); }
    std::wstring WhisperStatus() const { return whisper_.StatusText(); }
    void InstallWhisperAsync();

    // Queries, Point-and-Ask, Red Pen, Routines
    void SubmitAsk(const std::wstring& text);
    void TriggerPointAndAsk(POINT cursorPx);
    void TriggerRedPenCheck();
    void RunRoutine(const SavedRoutine& r);
    void SaveLastAsRoutine(const std::wstring& name = L"");
    void KeepLastPointGuide();
    void RunMorningRoutine();

    // Hands Ask-First confirmation
    void ResolveAskFirst(bool approved);
    void StopAll(); // Panic stop

    // Speaking Practice
    void StartCoach(int trackIdx, int minutes);
    void StopCoach();
    void Tick(float dtSec);

    AssistantSnapshot GetSnapshot() const;

    // Expose local reflex for instant tests
    bool TryLocalReflex(const std::wstring& input, std::wstring& outOutcome);

private:
    void LoadSecretConfig();
    void SaveSecretConfig();

    static bool StartWaveCapture(AssistantEngine* self);
    void WaveCaptureLoop(HANDLE ev, HWAVEIN hwi);
    void HandleAudioFinished(std::vector<int16_t> samples, bool dictationMode);

    bool CallAiTextOrVision(const std::wstring& systemPrompt, const std::wstring& userPrompt,
                            const std::vector<uint8_t>* imageBytes, const char* imageMime,
                            const std::vector<uint8_t>* audioBytes, const char* audioMime,
                            std::wstring& outResponse);

    void RunHandsPlanLocked(std::vector<HandsStep> steps, size_t startIdx);
    static bool IsDangerousHandsStep(const HandsStep& st, std::wstring& outReason);
    static bool ExecuteSingleHandsStep(const HandsStep& st);
    static bool PasteDictationText(const std::wstring& text);
    void SpeakTextAsync(const std::wstring& text);
    void NotifyChanged();

    HWND notifyHwnd_ = nullptr;
    KnowledgeVault* vault_ = nullptr;
    ScreenOverlay* overlay_ = nullptr;
    NusWhisper whisper_;
    AssistantCallbacks cb_;

    mutable std::mutex mu_;
    AiProvider provider_ = AiProvider::Gemini;
    std::wstring modelName_ = L"gemini-2.5-flash";
    std::wstring apiKey_;
    bool handsEnabled_ = false;
    bool voiceReply_ = true;
    AssistantPhase phase_ = AssistantPhase::Idle;
    float voiceLevel_ = 0.0f;
    std::wstring lastPrompt_;
    std::wstring lastReply_;
    std::wstring lastAction_;
    std::vector<std::wstring> lastCommandHistory_;

    // Point guide pending Keep
    bool hasLastPoint_ = false;
    std::wstring lastPointTitle_;
    std::wstring lastPointDetail_;
    std::wstring lastPointHint_;

    // Ask First gate
    AskFirstPrompt askFirst_;
    std::vector<HandsStep> pendingHandsSteps_;
    size_t pendingHandsIdx_ = 0;

    // Speaking coach
    CoachState coach_;

    // Audio capture state
    void* waveIn_ = nullptr;
    HANDLE waveEv_ = nullptr;
    HANDLE waveThread_ = nullptr;
    bool capturing_ = false;
    bool captureDictation_ = false;
    std::mutex audioMu_;
    std::vector<int16_t> pcmSamples_;
    std::vector<uint8_t> waveHeaders_[4];
    std::vector<int16_t> waveBufs_[4];
    volatile bool shuttingDown_ = false;
};
