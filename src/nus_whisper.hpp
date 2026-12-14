#pragma once
#include "common.hpp"
#include <functional>

// Native C++ port of potlakai/nus-companion's local STT architecture:
// - src/stt-local.js (whisper-cli fallback, MIN_BYTES, RMS_GATE)
// - src/whisper-server.js (resident loopback whisper-server, audioCtxFor, CAREFUL_FIELDS)
// - companion/src/reflex/listen.js (collapseLoops, dropRepeatedSentences, plausible, clean)
// - scripts/setup-voice.js (auto-fetch b4938 + ggml-base.en-q5_1.bin on fresh machines)

class NusWhisper {
public:
    NusWhisper();
    ~NusWhisper();

    void Init();
    void Shutdown();

    bool IsAvailable() const;
    bool IsDownloading() const { return downloading_; }
    std::wstring StatusText() const;

    // Downloads whisper-bin-x64.zip (b4938) + ggml-base.en-q5_1.bin into %LOCALAPPDATA%\FluidicIsland\ if missing
    void EnsureInstalledAsync(std::function<void(const std::wstring&)> onProgress);

    // Keeps resident whisper-server.exe warm on 127.0.0.1 for ~0.2s latency
    void WarmAsync();

    // Transcribe 16kHz mono PCM/WAV cleanly through server (primary) or whisper-cli (fallback)
    bool TranscribePcm16(const std::vector<int16_t>& pcm, bool carefulMode, std::wstring& outText, std::wstring& outErr);

    // Exact ports from nus-companion/src/whisper-server.js & companion/src/reflex/listen.js
    static int AudioCtxForMs(double ms);
    static double Rms16(const std::vector<int16_t>& pcm);
    static std::wstring CollapseLoops(const std::wstring& text);
    static std::wstring DropRepeatedSentences(const std::wstring& text);
    static bool Plausible(const std::wstring& text, double audioMs);
    static std::wstring CleanTranscript(const std::wstring& raw, double audioMs);

private:
    bool EnsureServerReadyLocked();
    void StopServerLocked();
    bool HttpTranscribeServer(const std::vector<uint8_t>& wav, int audioCtx, bool careful, std::string& outJson);
    bool RunCliTranscribe(const std::vector<uint8_t>& wav, double audioMs, std::string& outStdout);

    std::wstring whisperDir_;
    std::wstring modelDir_;
    std::wstring cliPath_;
    std::wstring serverPath_;
    std::wstring modelPath_;

    mutable std::mutex mu_;
    HANDLE serverProc_ = nullptr;
    uint16_t serverPort_ = 0;
    std::string prefix_;
    std::string route_;
    volatile bool downloading_ = false;
    volatile bool shuttingDown_ = false;
};
