#pragma once
#include "common.hpp"

class SensorMonitor {
public:
    SensorMonitor();
    ~SensorMonitor();

    void Start(HWND ownHwnd);
    void Stop();
    SystemStats GetSnapshot();
    void RefreshNow();
    bool KillProcessByPid(uint32_t pid);

private:
    void WorkerLoop();

    HWND ownHwnd_ = nullptr;
    std::mutex mu_;
    SystemStats stats_;
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    HANDLE thread_ = nullptr;
};
