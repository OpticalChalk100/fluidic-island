#pragma once
#include "common.hpp"
#include <functional>

struct CapturedToastNotif {
    uint32_t id = 0;
    std::wstring appName;
    std::wstring aumid;
    std::wstring title;
    std::wstring body;
    std::chrono::steady_clock::time_point receivedAt{};
};

// Native Windows 10/11 Offline OCR via Windows.Media.Ocr (zero API key required)
bool RunOfflineOcrOnBgra(const uint8_t* bgra, int width, int height, std::wstring& outText);
bool RunOfflineOcrOnFile(const std::wstring& imagePath, std::wstring& outText);

// Native Windows Toast Notification Listener via Windows.UI.Notifications.Management
class ToastNotificationWatcher {
public:
    ToastNotificationWatcher();
    ~ToastNotificationWatcher();

    void Start(HWND notifyHwnd, UINT notifyMsg);
    void Stop();
    void SetEnabled(bool enabled);
    bool IsAllowed() const { return accessAllowed_; }

    bool PopLatest(CapturedToastNotif& outLatest, int& outUnreadCount);
    void DismissNotification(uint32_t id);
    void ClearUnread();

private:
    void WorkerLoop();

    HWND notifyHwnd_ = nullptr;
    UINT notifyMsg_ = 0;
    HANDLE stopEv_ = nullptr;
    HANDLE thread_ = nullptr;
    volatile bool enabled_ = true;
    volatile bool accessAllowed_ = false;
    volatile bool running_ = false;

    mutable std::mutex mu_;
    std::vector<uint32_t> seenIds_;
    std::vector<CapturedToastNotif> pending_;
    int unreadCount_ = 0;
};
