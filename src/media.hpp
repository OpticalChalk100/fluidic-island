#pragma once
#include "common.hpp"
#include <deque>

class MediaController {
public:
    MediaController();
    ~MediaController();

    void Start();
    void Stop();

    MediaInfo GetSnapshot();
    void GetSpectrum(std::array<float, 6>& outBands, float& outBeat);
    void PlayPause();
    void Next();
    void Previous();
    void Seek(double positionSec);
    void SetMasterVolume(float level01);
    void ToggleMute();
    void AdjustMasterVolume(float delta01);
    bool ToggleMicMute();
    std::wstring CycleOutputDevice();

private:
    struct PendingCmd {
        int cmd = 0; // 1=playpause, 2=next, 3=prev, 4=seek
        bool targetPlay = false;
        int64_t seekTicks = 0;
    };

    void WorkerLoop();
    void CmdLoop();
    void AudioLoop();
    void EnqueueCmd(const PendingCmd& c);
    void SendCommand(int cmd); // 1=toggle, 2=next, 3=prev

    std::mutex mu_;
    MediaInfo info_;
    int pendingPlayTarget_ = -1; // -1=none, 0=paused, 1=playing
    uint64_t pendingPlayUntilMs_ = 0;
    uint64_t lastSnapshotMs_ = 0;
    double optimisticPosSec_ = 0.0;
    bool hasPendingSeek_ = false;
    double pendingSeekSec_ = 0.0;
    uint64_t pendingSeekUntilMs_ = 0;
    int fastPollCount_ = 0;

    std::mutex cmdMu_;
    std::deque<PendingCmd> cmdQueue_;

    std::mutex specMu_;
    std::array<float, 6> spectrum_{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float beatEnergy_ = 0.0f;
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    HANDLE cmdWakeEvent_ = nullptr;
    HANDLE workerThread_ = nullptr;
    HANDLE cmdThread_ = nullptr;
    HANDLE audioThread_ = nullptr;
};
