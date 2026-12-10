#pragma once
#include "common.hpp"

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
    void WorkerLoop();
    void AudioLoop();
    void SendCommand(int cmd); // 1=toggle, 2=next, 3=prev

    std::mutex mu_;
    MediaInfo info_;
    std::mutex specMu_;
    std::array<float, 6> spectrum_{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float beatEnergy_ = 0.0f;
    HANDLE stopEvent_ = nullptr;
    HANDLE workerThread_ = nullptr;
    HANDLE audioThread_ = nullptr;
};
