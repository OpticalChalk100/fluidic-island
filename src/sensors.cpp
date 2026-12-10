#include "sensors.hpp"
#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <tcpmib.h>
#include <netioapi.h>
#include <setupapi.h>
#include <devguid.h>
#include <devpkey.h>
#include <tlhelp32.h>
#include <cfgmgr32.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <unordered_map>
#include <unordered_set>

namespace {

// {104EA319-6EE2-4701-BD47-8DDBF425BBE5}, pid 2
constexpr DEVPROPKEY PKEY_BthBattery = {
    {0x104EA319, 0x6EE2, 0x4701, {0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5}}, 2
};
// {83DA6326-97A6-4088-9453-A1923F573B29}, pid 15 (Device IsConnected / present in PnP)
constexpr DEVPROPKEY PKEY_DevIsConnected = {
    {0x83DA6326, 0x97A6, 0x4088, {0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29}}, 15
};
constexpr DEVPROPKEY PKEY_LocalName = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}}, 10
};
constexpr DEVPROPKEY PKEY_LocalFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14
};

uint64_t FtToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// Scan all visible windows for true fullscreen (no caption bar + covers >=95% of monitor).
// A maximized window keeps its title bar (WS_CAPTION) so it won't trigger this.
static bool IsAnyWindowTrueFullscreen(HWND selfHwnd) {
    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    long thresholdW = (long)((mi.rcMonitor.right - mi.rcMonitor.left) * 0.95);
    long thresholdH = (long)((mi.rcMonitor.bottom - mi.rcMonitor.top) * 0.95);

    struct Ctx {
        HWND self;
        long tw, th;
        MONITORINFO* mi;
        bool* found;
    };
    Ctx ctx{selfHwnd, thresholdW, thresholdH, &mi, new bool(false)};

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!h || h == c->self) return TRUE;
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
            return TRUE;
        wchar_t cls[128] = {};
        GetClassNameW(h, cls, 128);
        if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            _wcsicmp(cls, L"SHELLDLL_DefView") == 0) return TRUE;
        RECT wr{}; if (!GetWindowRect(h, &wr)) return TRUE;
        if ((wr.right - wr.left) < 100 || (wr.bottom - wr.top) < 100) return TRUE;
        long interLeft = std::max(wr.left, c->mi->rcMonitor.left);
        long interRight = std::min(wr.right, c->mi->rcMonitor.right);
        long interTop = std::max(wr.top, c->mi->rcMonitor.top);
        long interBottom = std::min(wr.bottom, c->mi->rcMonitor.bottom);
        if (interRight <= interLeft || interBottom <= interTop) return TRUE;
        long interW = interRight - interLeft;
        long interH = interBottom - interTop;
        if (interW >= c->tw && interH >= c->th) {
            LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
            if ((style & WS_CAPTION) == 0) { *c->found = true; return FALSE; }
        }
        return !*c->found;
    }, reinterpret_cast<LPARAM>(&ctx));

    bool found = *ctx.found;
    delete ctx.found;
    return found;
}

bool IsForegroundFullscreen(HWND ownHwnd) {
    // Use the EnumWindows approach: detects ANY true fullscreen window, not just foreground
    return IsAnyWindowTrueFullscreen(ownHwnd);
}

std::vector<BluetoothDeviceBattery> ReadBluetoothBatteries() {
    std::vector<BluetoothDeviceBattery> out;
    HDEVINFO hDev = SetupDiGetClassDevsW(nullptr, L"BTH", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hDev == INVALID_HANDLE_VALUE) {
        hDev = SetupDiGetClassDevsW(nullptr, L"BTHLE", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    }
    auto scanEnum = [&](const wchar_t* enumerator) {
        HDEVINFO set = SetupDiGetClassDevsW(nullptr, enumerator, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (set == INVALID_HANDLE_VALUE) return;
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &did); idx++) {
            DEVPROPTYPE type = 0;
            BYTE bat = 0;
            DWORD req = 0;
            if (!SetupDiGetDevicePropertyW(set, &did, &PKEY_BthBattery, &type, &bat, sizeof(bat), &req, 0))
                continue;
            if (bat > 100) continue;

            // Skip disconnected/stale PnP nodes when IsConnected property is available and FALSE
            DEVPROP_BOOLEAN conn = DEVPROP_TRUE;
            DEVPROPTYPE ctype = 0;
            if (SetupDiGetDevicePropertyW(set, &did, &PKEY_DevIsConnected, &ctype, reinterpret_cast<PBYTE>(&conn), sizeof(conn), &req, 0)) {
                if (conn == DEVPROP_FALSE) continue;
            }

            wchar_t name[256] = {};
            DEVPROPTYPE ntype = 0;
            if (!SetupDiGetDevicePropertyW(set, &did, &PKEY_LocalName, &ntype, reinterpret_cast<PBYTE>(name), sizeof(name), &req, 0)) {
                SetupDiGetDevicePropertyW(set, &did, &PKEY_LocalFriendlyName, &ntype, reinterpret_cast<PBYTE>(name), sizeof(name), &req, 0);
            }
            if (name[0] == L'\0') wcscpy_s(name, L"Bluetooth Device");

            // Avoid duplicate device names (e.g. HFP + LE nodes for same headset)
            bool dup = false;
            for (auto& existing : out) {
                if (_wcsicmp(existing.name.c_str(), name) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) out.push_back({name, static_cast<int>(bat)});
        }
        SetupDiDestroyDeviceInfoList(set);
    };
    if (hDev != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(hDev);
    scanEnum(L"BTHENUM");
    scanEnum(L"BTHLE");
    scanEnum(L"BTHLEDevice");
    return out;
}

AiToolStatus ReadAiToolStatus() {
    AiToolStatus st;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"Antigravity IDE.exe") == 0 ||
                    _wcsicmp(pe.szExeFile, L"Antigravity.exe") == 0) {
                    st.antigravityRunning = true;
                } else if (_wcsicmp(pe.szExeFile, L"agy.exe") == 0) {
                    st.cliPresent = true;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    wchar_t* profile = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &profile)) && profile) {
        FILETIME nowFt{};
        GetSystemTimeAsFileTime(&nowFt);
        uint64_t nowU64 = FtToU64(nowFt);
        constexpr uint64_t day100ns = 24ULL * 3600ULL * 10000000ULL;

        std::wstring dirs[2] = {
            std::wstring(profile) + L"\\.gemini\\antigravity\\conversations",
            std::wstring(profile) + L"\\.gemini\\antigravity-cli\\conversations"
        };
        for (const auto& d : dirs) {
            WIN32_FIND_DATAW fd{};
            HANDLE fh = FindFirstFileW((d + L"\\*").c_str(), &fd);
            if (fh == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fn = fd.cFileName;
                if (fn.ends_with(L".pb") || fn.ends_with(L".db")) {
                    st.sessionCount++;
                    uint64_t m = FtToU64(fd.ftLastWriteTime);
                    if (nowU64 > m && (nowU64 - m) <= day100ns) st.recent24hSessions++;
                }
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        CoTaskMemFree(profile);
    }
    return st;
}

int MeasurePingMs() {
    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) return -1;
    char sendData[16] = "PulseIslandPing";
    uint8_t replyBuf[sizeof(ICMP_ECHO_REPLY) + 32]{};
    DWORD n = IcmpSendEcho(icmp, htonl(0x01010101u), sendData, sizeof(sendData), nullptr, replyBuf, sizeof(replyBuf), 800);
    if (n == 0) {
        n = IcmpSendEcho(icmp, htonl(0x08080808u), sendData, sizeof(sendData), nullptr, replyBuf, sizeof(replyBuf), 800);
    }
    int ms = -1;
    if (n > 0) {
        auto* rep = reinterpret_cast<ICMP_ECHO_REPLY*>(replyBuf);
        if (rep->Status == IP_SUCCESS) ms = static_cast<int>(rep->RoundTripTime);
    }
    IcmpCloseHandle(icmp);
    return ms;
}

std::vector<DevPortEntry> ReadDevPorts() {
    std::unordered_map<uint32_t, std::wstring> pidNames;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                pidNames[pe.th32ProcessID] = pe.szExeFile;
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    std::unordered_map<uint16_t, DevPortEntry> byPort;
    auto collectAf = [&](ULONG af) {
        DWORD sz = 0;
        GetExtendedTcpTable(nullptr, &sz, FALSE, af, TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (sz == 0) return;
        std::vector<uint8_t> buf(sz);
        if (GetExtendedTcpTable(buf.data(), &sz, FALSE, af, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return;

        if (af == AF_INET) {
            auto* tbl = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < tbl->dwNumEntries; i++) {
                const auto& r = tbl->table[i];
                uint16_t port = ntohs(static_cast<u_short>(r.dwLocalPort));
                uint32_t pid = r.dwOwningPid;
                if (pid <= 4 || port == 0 || port >= 49152) continue;
                auto it = pidNames.find(pid);
                std::wstring pname = (it != pidNames.end()) ? it->second : L"process";
                if (_wcsicmp(pname.c_str(), L"svchost.exe") == 0 || _wcsicmp(pname.c_str(), L"lsass.exe") == 0 ||
                    _wcsicmp(pname.c_str(), L"services.exe") == 0 || _wcsicmp(pname.c_str(), L"wininit.exe") == 0) continue;
                if (byPort.find(port) == byPort.end()) byPort[port] = {port, pid, pname};
            }
        } else {
            auto* tbl = reinterpret_cast<MIB_TCP6TABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < tbl->dwNumEntries; i++) {
                const auto& r = tbl->table[i];
                uint16_t port = ntohs(static_cast<u_short>(r.dwLocalPort));
                uint32_t pid = r.dwOwningPid;
                if (pid <= 4 || port == 0 || port >= 49152) continue;
                auto it = pidNames.find(pid);
                std::wstring pname = (it != pidNames.end()) ? it->second : L"process";
                if (_wcsicmp(pname.c_str(), L"svchost.exe") == 0 || _wcsicmp(pname.c_str(), L"lsass.exe") == 0 ||
                    _wcsicmp(pname.c_str(), L"services.exe") == 0 || _wcsicmp(pname.c_str(), L"wininit.exe") == 0) continue;
                if (byPort.find(port) == byPort.end()) byPort[port] = {port, pid, pname};
            }
        }
    };
    collectAf(AF_INET);
    collectAf(AF_INET6);

    auto devPriority = [](uint16_t p) {
        if ((p >= 3000 && p <= 3999) || (p >= 5000 && p <= 5999) || (p >= 8000 && p <= 8999) ||
            p == 4200 || p == 4321 || p == 11434 || p == 80 || p == 443) return 0;
        if (p >= 1024 && p < 49152) return 1;
        return 2;
    };

    std::vector<DevPortEntry> out;
    out.reserve(byPort.size());
    for (auto& kv : byPort) out.push_back(std::move(kv.second));
    std::sort(out.begin(), out.end(), [&](const DevPortEntry& a, const DevPortEntry& b) {
        int pa = devPriority(a.port), pb = devPriority(b.port);
        if (pa != pb) return pa < pb;
        return a.port < b.port;
    });
    if (out.size() > 10) out.resize(10);
    return out;
}

} // namespace

SensorMonitor::SensorMonitor() {
    stats_.cpuHistory.assign(60, 0.0f);
    stats_.netHistory.assign(60, 0.0f);
}

SensorMonitor::~SensorMonitor() { Stop(); }

void SensorMonitor::Start(HWND ownHwnd) {
    ownHwnd_ = ownHwnd;
    if (thread_) return;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<SensorMonitor*>(p)->WorkerLoop();
        return 0;
    }, this, 0, nullptr);
}

void SensorMonitor::Stop() {
    if (stopEvent_) SetEvent(stopEvent_);
    if (wakeEvent_) SetEvent(wakeEvent_);
    if (thread_) {
        WaitForSingleObject(thread_, 2000);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void SensorMonitor::RefreshNow() {
    if (wakeEvent_) SetEvent(wakeEvent_);
}

bool SensorMonitor::KillProcessByPid(uint32_t pid) {
    if (pid <= 4 || pid == GetCurrentProcessId()) return false;
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return false;
    BOOL ok = TerminateProcess(h, 1);
    CloseHandle(h);
    if (ok) RefreshNow();
    return ok != FALSE;
}

SystemStats SensorMonitor::GetSnapshot() {
    std::lock_guard<std::mutex> lk(mu_);
    return stats_;
}

void SensorMonitor::WorkerLoop() {
    FILETIME prevIdle{}, prevKernel{}, prevUser{};
    GetSystemTimes(&prevIdle, &prevKernel, &prevUser);

    uint64_t prevRx = 0, prevTx = 0;
    bool hasNetBaseline = false;
    auto prevTime = std::chrono::steady_clock::now();

    std::vector<float> cpuHist(60, 0.0f);
    std::vector<float> netHist(60, 0.0f);
    std::vector<BluetoothDeviceBattery> cachedBt;
    std::vector<DevPortEntry> cachedPorts;
    AiToolStatus cachedAi;
    int cachedPing = -1;
    int tickCount = 0;

    HANDLE waits[2] = {stopEvent_, wakeEvent_};
    bool lastFs = false;
    int fsStableTicks = 0;
    while (true) {
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 250); // poll 4x/sec for responsive fullscreen detection
        if (wr == WAIT_OBJECT_0) break;
        bool forced = (wr == WAIT_OBJECT_0 + 1);
        SystemStats next;
        bool fsNow = IsForegroundFullscreen(ownHwnd_);
        // Require 2 consecutive ticks (500ms) before changing state, to avoid flicker
        if (fsNow == lastFs) {
            fsStableTicks++;
        } else {
            fsStableTicks = 0;
        }
        if (fsStableTicks >= 2 || forced) {
            next.fullscreenAppActive = fsNow;
            lastFs = fsNow;
        } else {
            next.fullscreenAppActive = lastFs;
        }

        // CPU
        FILETIME idle{}, kernel{}, user{};
        if (GetSystemTimes(&idle, &kernel, &user)) {
            uint64_t di = FtToU64(idle) - FtToU64(prevIdle);
            uint64_t dk = FtToU64(kernel) - FtToU64(prevKernel);
            uint64_t du = FtToU64(user) - FtToU64(prevUser);
            uint64_t total = dk + du;
            if (total > 0) {
                float busy = static_cast<float>(total - di) * 100.0f / static_cast<float>(total);
                next.cpuPercent = std::clamp(busy, 0.0f, 100.0f);
            }
            prevIdle = idle; prevKernel = kernel; prevUser = user;
        }

        // RAM
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            next.ramPercent = static_cast<float>(ms.dwMemoryLoad);
            next.ramTotalGb = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
            next.ramUsedGb = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0);
        }

        // Network RX / TX
        MIB_IF_TABLE2* tbl = nullptr;
        auto now = std::chrono::steady_clock::now();
        double dtSec = std::max(0.2, std::chrono::duration<double>(now - prevTime).count());
        prevTime = now;
        if (GetIfTable2(&tbl) == NO_ERROR && tbl) {
            uint64_t rx = 0, tx = 0;
            for (ULONG i = 0; i < tbl->NumEntries; i++) {
                const auto& r = tbl->Table[i];
                if (r.OperStatus != IfOperStatusUp) continue;
                if (r.Type == IF_TYPE_SOFTWARE_LOOPBACK || r.Type == IF_TYPE_TUNNEL) continue;
                if (r.InterfaceAndOperStatusFlags.FilterInterface) continue;
                rx += r.InOctets;
                tx += r.OutOctets;
            }
            FreeMibTable(tbl);
            if (hasNetBaseline && rx >= prevRx && tx >= prevTx) {
                next.netDownKBps = static_cast<double>(rx - prevRx) / 1024.0 / dtSec;
                next.netUpKBps = static_cast<double>(tx - prevTx) / 1024.0 / dtSec;
            }
            prevRx = rx; prevTx = tx; hasNetBaseline = true;
        }

        // Battery
        SYSTEM_POWER_STATUS ps{};
        if (GetSystemPowerStatus(&ps)) {
            next.onAcPower = (ps.ACLineStatus == 1);
            if (ps.BatteryLifePercent <= 100) next.batteryPercent = ps.BatteryLifePercent;
            next.batteryCharging = ((ps.BatteryFlag & 8) != 0);
            if (ps.BatteryLifeTime != 0xFFFFFFFF) next.batteryLifeSec = static_cast<int>(ps.BatteryLifeTime);
        }

        // Refresh Bluetooth, Dev Ports, Ping & AI info periodically or when woken
        if (forced || tickCount % 5 == 0) {
            cachedBt = ReadBluetoothBatteries();
            cachedAi = ReadAiToolStatus();
            cachedPorts = ReadDevPorts();
        }
        if (forced || tickCount % 10 == 0) {
            cachedPing = MeasurePingMs();
        }
        tickCount++;

        cpuHist.erase(cpuHist.begin());
        cpuHist.push_back(next.cpuPercent);
        float netLog = static_cast<float>(std::min(100.0, std::log10(1.0 + next.netDownKBps) * 25.0));
        netHist.erase(netHist.begin());
        netHist.push_back(netLog);

        next.cpuHistory = cpuHist;
        next.netHistory = netHist;
        next.btBatteries = cachedBt;
        next.devPorts = cachedPorts;
        next.pingMs = cachedPing;
        next.ai = cachedAi;

        {
            std::lock_guard<std::mutex> lk(mu_);
            stats_ = std::move(next);
        }
    }
}
