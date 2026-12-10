#pragma once
#include "common.hpp"
#include <functional>
#include <unordered_map>

struct HitodamaAction {
    std::wstring type;
    int intVal = 0;
    std::wstring textVal;
    std::wstring browser;
    HitodamaAction() = default;
    HitodamaAction(std::wstring t, int i = 0, std::wstring txt = {}, std::wstring br = {})
        : type(std::move(t)), intVal(i), textVal(std::move(txt)), browser(std::move(br)) {}
};

struct HitodamaContext {
    std::wstring apiKey;
    bool voiceReply = true;
    bool wakeWordEnabled = true;
    std::wstring nowPlaying;
    std::wstring cpuRamBat;
    std::wstring weather;
};

enum class HitodamaPhase : int {
    Idle = 0,
    Listening = 1,
    Thinking = 2,
    Speaking = 3
};

struct HitodamaStatus {
    HitodamaPhase phase = HitodamaPhase::Idle;
    float voiceLevel = 0.0f;
    bool hasApiKey = false;
    bool wakeEngineRunning = false;
    bool micAvailable = false;
    float wakeVoiceLevel = 0.0f;
    std::wstring wakeError;
    std::wstring lastPrompt;
    std::wstring lastReply;
    std::wstring lastAction;
};

class HitodamaAssistant {
public:
    using ActionCb = std::function<void(const std::vector<HitodamaAction>&)>;
    using WakeCb = std::function<void()>;
    using ContextGetter = std::function<HitodamaContext()>;

    HitodamaAssistant();
    ~HitodamaAssistant();

    void SetCallbacks(ActionCb, WakeCb, ContextGetter);
    void StartWakeEngine(bool);
    void SetWakeWordEnabled(bool);
    void Shutdown();

    void ToggleListening(const HitodamaContext&);
    void SubmitText(const std::wstring&, const HitodamaContext&);
    void StopSpeaking();

    HitodamaStatus GetStatus() const { return status_; }
    bool WakeEngineRunning() const { return false; }
    bool MicAvailable() const { return false; }
    std::wstring WakeError() const { return {}; }
    void RestartWakeEngine(bool) {}

private:
    HitodamaStatus status_;
};
