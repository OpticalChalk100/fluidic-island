#include "assistant_engine.hpp"
#include <wincrypt.h>
#include <winhttp.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <sapi.h>
#include <shlobj.h>
#include <shellapi.h>
#include <psapi.h>
#include <unordered_map>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace fs = std::filesystem;

namespace {

// Explicit SAPI Voice GUIDs so MinGW links cleanly without extra SDK import libs
const CLSID kClsidSpVoice        = {0x96749377, 0x3391, 0x11D2, {0x9E, 0xE3, 0x00, 0xC0, 0x4F, 0x79, 0x73, 0x96}};
const IID   kIidISpVoice         = {0x6C44DF74, 0x72B9, 0x4992, {0xA1, 0xEC, 0xEF, 0x99, 0x6E, 0x04, 0x22, 0xD4}};

std::wstring ToLowerW(const std::wstring& s) {
    std::wstring o = s;
    for (auto& c : o) c = static_cast<wchar_t>(towlower(c));
    return o;
}

std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string Base64Encode(const uint8_t* data, size_t len) {
    static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kB64[(v >> 18) & 0x3F]);
        out.push_back(kB64[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kB64[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kB64[v & 0x3F] : '=');
    }
    return out;
}

std::string JsonEscapeUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

std::string UnescapeJsonString(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char n = raw[++i];
            if (n == 'n') out.push_back('\n');
            else if (n == 'r') out.push_back('\r');
            else if (n == 't') out.push_back('\t');
            else if (n == '"' || n == '\\' || n == '/') out.push_back(n);
            else if (n == 'u' && i + 4 < raw.size()) {
                unsigned int cp = 0;
                if (sscanf(raw.c_str() + i + 1, "%4x", &cp) == 1) {
                    if (cp < 0x80) out.push_back(static_cast<char>(cp));
                    else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    i += 4;
                }
            } else {
                out.push_back(n);
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool ExtractJsonStringField(const std::string& json, const char* key, std::string& outVal, size_t startFrom = 0) {
    std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat, startFrom);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == '\t')) pos++;
    if (pos >= json.size() || json[pos] != '"') return false;
    pos++;
    std::string raw;
    bool esc = false;
    while (pos < json.size()) {
        char c = json[pos++];
        if (esc) {
            raw.push_back('\\');
            raw.push_back(c);
            esc = false;
        } else if (c == '\\') {
            esc = true;
        } else if (c == '"') {
            outVal = UnescapeJsonString(raw);
            return true;
        } else {
            raw.push_back(c);
        }
    }
    return false;
}

std::vector<uint8_t> BuildWavFromPcm16(const std::vector<int16_t>& pcm, uint32_t sampleRate = 16000) {
    uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    uint32_t riffSz = 36 + dataBytes;
    std::vector<uint8_t> wav(44 + dataBytes);
    auto wr32 = [&](size_t off, uint32_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };
    auto wr16 = [&](size_t off, uint16_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    std::memcpy(wav.data(), "RIFF", 4);
    wr32(4, riffSz);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    wr32(16, 16);
    wr16(20, 1); // PCM
    wr16(22, 1); // Mono
    wr32(24, sampleRate);
    wr32(28, sampleRate * 2);
    wr16(32, 2);
    wr16(34, 16);
    std::memcpy(wav.data() + 36, "data", 4);
    wr32(40, dataBytes);
    if (dataBytes > 0) std::memcpy(wav.data() + 44, pcm.data(), dataBytes);
    return wav;
}

bool HttpPostJson(const std::wstring& host, INTERNET_PORT port, bool useHttps,
                  const std::wstring& path, const std::wstring& extraHeaders,
                  const std::string& body, std::string& outResp, DWORD& outStatus) {
    outResp.clear();
    outStatus = 0;
    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 5000, 8000, 15000, 25000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), port, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, useHttps ? WINHTTP_FLAG_SECURE : 0);
    bool ok = false;
    if (hReq) {
        std::wstring hdrs = L"Content-Type: application/json\r\n" + extraHeaders;
        if (WinHttpSendRequest(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
                               const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                               static_cast<DWORD>(body.size()), 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD sz = sizeof(outStatus);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &outStatus, &sz, nullptr);
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && outResp.size() < 2 * 1024 * 1024) {
                std::string chunk(avail, '\0');
                DWORD rd = 0;
                if (WinHttpReadData(hReq, chunk.data(), avail, &rd) && rd > 0) outResp.append(chunk.data(), rd);
                else break;
            }
            ok = (outStatus >= 200 && outStatus < 300);
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

bool HttpPostMultipartAudioOpenAI(const std::wstring& apiKey, const std::vector<uint8_t>& wavBytes, std::string& outText) {
    outText.clear();
    std::string boundary = "----FluidicIslandBoundary7f8e9a";
    std::string body;
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-1\r\n";
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wavBytes.data()), wavBytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 5000, 8000, 15000, 25000);
    HINTERNET hConn = WinHttpConnect(hSess, L"api.openai.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", L"/v1/audio/transcriptions", nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    bool ok = false;
    if (hReq) {
        std::wstring hdrs = L"Authorization: Bearer " + apiKey + L"\r\nContent-Type: multipart/form-data; boundary=" + Utf8ToWide(boundary) + L"\r\n";
        if (WinHttpSendRequest(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
                               const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                               static_cast<DWORD>(body.size()), 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
            std::string resp;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                std::string ch(avail, '\0');
                DWORD rd = 0;
                if (WinHttpReadData(hReq, ch.data(), avail, &rd) && rd > 0) resp.append(ch.data(), rd);
                else break;
            }
            if (status >= 200 && status < 300) ok = ExtractJsonStringField(resp, "text", outText);
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

void SendKeyChord(WORD modVk, WORD vk) {
    INPUT ins[4]{};
    int n = 0;
    if (modVk) {
        ins[n].type = INPUT_KEYBOARD;
        ins[n].ki.wVk = modVk;
        n++;
    }
    ins[n].type = INPUT_KEYBOARD;
    ins[n].ki.wVk = vk;
    n++;
    ins[n].type = INPUT_KEYBOARD;
    ins[n].ki.wVk = vk;
    ins[n].ki.dwFlags = KEYEVENTF_KEYUP;
    n++;
    if (modVk) {
        ins[n].type = INPUT_KEYBOARD;
        ins[n].ki.wVk = modVk;
        ins[n].ki.dwFlags = KEYEVENTF_KEYUP;
        n++;
    }
    SendInput(static_cast<UINT>(n), ins, sizeof(INPUT));
}

void SendUnicodeString(const std::wstring& s) {
    std::vector<INPUT> ins;
    ins.reserve(s.size() * 2);
    for (wchar_t ch : s) {
        INPUT dn{};
        dn.type = INPUT_KEYBOARD;
        dn.ki.wScan = ch;
        dn.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = dn;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        ins.push_back(dn);
        ins.push_back(up);
    }
    if (!ins.empty()) SendInput(static_cast<UINT>(ins.size()), ins.data(), sizeof(INPUT));
}

bool IsFluidicOwnWindow(HWND h) {
    wchar_t cls[96]{};
    GetClassNameW(h, cls, 95);
    return _wcsicmp(cls, L"FluidicIslandStageWnd") == 0 ||
           _wcsicmp(cls, L"FluidicOverlayWnd") == 0 ||
           _wcsicmp(cls, L"FluidicWallDockWnd") == 0 ||
           _wcsicmp(cls, L"FluidicWallHostWnd") == 0 ||
           _wcsicmp(cls, L"FluidicWallQuickWnd") == 0 ||
           _wcsicmp(cls, L"FluidicWallPreviewWnd") == 0 ||
           _wcsicmp(cls, L"Progman") == 0 ||
           _wcsicmp(cls, L"WorkerW") == 0 ||
           _wcsicmp(cls, L"Shell_TrayWnd") == 0;
}

bool WindowMatchesHint(HWND h, const std::wstring& hint) {
    if (hint.empty()) return false;
    std::wstring lowHint = ToLowerW(hint);
    wchar_t title[512]{};
    GetWindowTextW(h, title, 511);
    std::wstring lowTitle = ToLowerW(title);
    if (!lowTitle.empty() && lowTitle.find(lowHint) != std::wstring::npos) return true;

    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != 0) {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t pbuf[MAX_PATH]{};
            DWORD plen = MAX_PATH;
            if (QueryFullProcessImageNameW(hp, 0, pbuf, &plen)) {
                std::wstring pname = ToLowerW(fs::path(pbuf).stem().wstring());
                if (lowHint == L"browser" &&
                    (pname == L"brave" || pname == L"chrome" || pname == L"msedge" ||
                     pname == L"firefox" || pname == L"opera" || pname == L"arc")) {
                    CloseHandle(hp);
                    return true;
                }
                if (pname.find(lowHint) != std::wstring::npos || lowHint.find(pname) != std::wstring::npos) {
                    CloseHandle(hp);
                    return true;
                }
            }
            CloseHandle(hp);
        }
    }
    return false;
}

void ForceBringToFront(HWND h) {
    if (!h || !IsWindow(h)) return;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    else if (!IsWindowVisible(h)) ShowWindow(h, SW_SHOW);

    AllowSetForegroundWindow(ASFW_ANY);
    HWND fg = GetForegroundWindow();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD curTid = GetCurrentThreadId();
    bool attached = (fgTid != 0 && fgTid != curTid) ? (AttachThreadInput(curTid, fgTid, TRUE) != 0) : false;

    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(h);
    SetForegroundWindow(h);

    if (attached) AttachThreadInput(curTid, fgTid, FALSE);

    // Exact potlakai/nus-companion hands.ps1 Activate() Alt-tap unlock if foreground lock still resisted
    if (GetForegroundWindow() != h) {
        keybd_event(VK_MENU, 0, 0, 0);
        keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
        SetForegroundWindow(h);
        BringWindowToTop(h);
    }
}

void SettleAndFocusAsync(std::wstring hint, HWND beforeFg) {
    std::thread([hint = std::move(hint), beforeFg]() {
        struct EnumCtx {
            std::wstring hint;
            HWND beforeFg;
            HWND matchedExisting = nullptr;
            HWND matchedNew = nullptr;
        };
        auto findTarget = [&](bool allowExisting) -> HWND {
            EnumCtx ctx{hint, beforeFg, nullptr, nullptr};
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                if (!IsWindowVisible(h) || IsFluidicOwnWindow(h)) return TRUE;
                RECT r{};
                if (!GetWindowRect(h, &r) || (r.right - r.left) < 120 || (r.bottom - r.top) < 80) return TRUE;
                LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                if (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                if (!c->hint.empty() && WindowMatchesHint(h, c->hint)) {
                    if (h != c->beforeFg && !c->matchedNew) c->matchedNew = h;
                    if (!c->matchedExisting) c->matchedExisting = h;
                } else if (c->hint.empty() && h != c->beforeFg && !c->matchedNew) {
                    c->matchedNew = h;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.matchedNew) return ctx.matchedNew;
            return allowExisting ? ctx.matchedExisting : nullptr;
        };

        // Wait up to 2.0s at 40ms intervals for newly launched window; fall back to existing matching window
        for (int iter = 0; iter < 45; ++iter) {
            HWND target = findTarget(iter >= 4);
            if (target) {
                ForceBringToFront(target);
                if (GetForegroundWindow() == target) break;
            }
            Sleep(40);
        }
    }).detach();
}

std::wstring ResolveExeCached(const std::wstring& exeName) {
    static std::mutex cacheMu;
    static std::unordered_map<std::wstring, std::wstring> cache;
    std::wstring key = ToLowerW(exeName);
    {
        std::lock_guard<std::mutex> lk(cacheMu);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
    }

    std::wstring found;
    // Exact port of companion/src/reflex/executor.js browserExe registry App Paths lookup
    for (HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        std::wstring sub = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + exeName;
        wchar_t val[MAX_PATH * 2]{};
        DWORD sz = sizeof(val);
        if (RegGetValueW(hive, sub.c_str(), L"", RRF_RT_REG_SZ, nullptr, val, &sz) == ERROR_SUCCESS) {
            std::wstring cand = TrimW(val);
            if (cand.size() >= 2 && cand.front() == L'"' && cand.back() == L'"') cand = cand.substr(1, cand.size() - 2);
            wchar_t exp[MAX_PATH * 2]{};
            if (ExpandEnvironmentStringsW(cand.c_str(), exp, MAX_PATH * 2) > 0) cand = exp;
            if (fs::exists(fs::path(cand))) { found = cand; break; }
        }
    }
    if (found.empty()) {
        wchar_t la[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) > 0) {
            std::wstring alias = std::wstring(la) + L"\\Microsoft\\WindowsApps\\" + exeName;
            if (fs::exists(fs::path(alias))) found = alias;
        }
    }
    if (found.empty()) {
        wchar_t buf[MAX_PATH]{};
        if (SearchPathW(nullptr, exeName.c_str(), nullptr, MAX_PATH, buf, nullptr) > 0) found = buf;
    }

    std::lock_guard<std::mutex> lk(cacheMu);
    cache[key] = found;
    return found;
}

void LaunchTargetToFront(const std::wstring& cmd, const std::wstring& focusHint, const std::wstring& args = {}) {
    AllowSetForegroundWindow(ASFW_ANY);
    HWND beforeFg = GetForegroundWindow();

    // If app is already open (e.g. Spotify/Brave/VS Code), focus it immediately BEFORE shell IPC even finishes!
    if (!focusHint.empty()) {
        HWND already = nullptr;
        struct FindCur { std::wstring hint; HWND out; } fc{focusHint, nullptr};
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(h) || IsFluidicOwnWindow(h)) return TRUE;
            auto* f = reinterpret_cast<FindCur*>(lp);
            if (WindowMatchesHint(h, f->hint)) { f->out = h; return FALSE; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&fc));
        already = fc.out;
        if (already && args.empty() && cmd.find(L"://") == std::wstring::npos) {
            ForceBringToFront(already);
            return;
        }
    }

    bool launchedDirect = false;
    if (cmd.find(L':') == std::wstring::npos && cmd.size() >= 4) {
        std::wstring exePath = ResolveExeCached(cmd);
        if (!exePath.empty()) {
            std::wstring cmdLine = L"\"" + exePath + L"\"";
            if (!args.empty()) cmdLine += L" \"" + args + L"\"";
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_SHOWNORMAL;
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> buf(cmdLine.begin(), cmdLine.end());
            buf.push_back(L'\0');
            if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                launchedDirect = true;
            }
        }
    }
    if (!launchedDirect) {
        ShellExecuteW(nullptr, L"open", cmd.c_str(), args.empty() ? nullptr : args.c_str(), nullptr, SW_SHOWNORMAL);
    }
    SettleAndFocusAsync(focusHint, beforeFg);
}

void OpenKnownFolder(REFKNOWNFOLDERID fid) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
        AllowSetForegroundWindow(ASFW_ANY);
        HWND beforeFg = GetForegroundWindow();
        ShellExecuteW(nullptr, L"open", p, nullptr, nullptr, SW_SHOWNORMAL);
        SettleAndFocusAsync(L"explorer", beforeFg);
        CoTaskMemFree(p);
    }
}

std::wstring UrlEncodeW(const std::wstring& w) {
    std::string s = WideToUtf8(w);
    std::string out;
    char hex[4];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
        else if (c == ' ') out.push_back('+');
        else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return Utf8ToWide(out);
}

} // namespace

AssistantEngine::AssistantEngine() = default;

AssistantEngine::~AssistantEngine() {
    Shutdown();
}

void AssistantEngine::Init(HWND notifyHwnd, KnowledgeVault* vault, ScreenOverlay* overlay, AssistantCallbacks cb) {
    notifyHwnd_ = notifyHwnd;
    vault_ = vault;
    overlay_ = overlay;
    cb_ = std::move(cb);
    shuttingDown_ = false;
    LoadSecretConfig();
    whisper_.Init();
    whisper_.WarmAsync();
}

void AssistantEngine::Shutdown() {
    shuttingDown_ = true;
    StopAudioCaptureAndRun(true);
    whisper_.Shutdown();
}

void AssistantEngine::InstallWhisperAsync() {
    whisper_.EnsureInstalledAsync([this](const std::wstring& msg) {
        if (cb_.showToast) cb_.showToast(msg);
        NotifyChanged();
    });
}

void AssistantEngine::NotifyChanged() {
    if (notifyHwnd_ && !shuttingDown_) {
        PostMessageW(notifyHwnd_, WM_APP + 220, 0, 0);
    }
}

void AssistantEngine::LoadSecretConfig() {
    std::wstring path = GetDataDir() + L"\\ai_secret.dat";
    bool loaded = false;
    std::ifstream in(fs::path(path), std::ios::binary);
    if (in) {
        std::vector<uint8_t> enc((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!enc.empty()) {
            DATA_BLOB inb{static_cast<DWORD>(enc.size()), enc.data()};
            DATA_BLOB outb{};
            if (CryptUnprotectData(&inb, nullptr, nullptr, nullptr, nullptr, 0, &outb) && outb.pbData) {
                std::string plain(reinterpret_cast<const char*>(outb.pbData), outb.cbData);
                LocalFree(outb.pbData);
                std::wstring wp = Utf8ToWide(plain);
                size_t p1 = wp.find(L'\n');
                size_t p2 = (p1 != std::wstring::npos) ? wp.find(L'\n', p1 + 1) : std::wstring::npos;
                size_t p3 = (p2 != std::wstring::npos) ? wp.find(L'\n', p2 + 1) : std::wstring::npos;
                if (p1 != std::wstring::npos && p2 != std::wstring::npos) {
                    int prv = std::clamp(_wtoi(wp.substr(0, p1).c_str()), 0, 3);
                    provider_ = static_cast<AiProvider>(prv);
                    modelName_ = wp.substr(p1 + 1, p2 - p1 - 1);
                    if (p3 != std::wstring::npos) {
                        apiKey_ = wp.substr(p2 + 1, p3 - p2 - 1);
                        handsEnabled_ = (wp.substr(p3 + 1) == L"1");
                    } else {
                        apiKey_ = wp.substr(p2 + 1);
                    }
                    loaded = true;
                }
            }
        }
    }
    if (!loaded || apiKey_.empty()) {
        wchar_t buf[512]{};
        if (GetEnvironmentVariableW(L"GEMINI_API_KEY", buf, 511) > 0) {
            provider_ = AiProvider::Gemini;
            modelName_ = L"gemini-2.5-flash";
            apiKey_ = buf;
        } else if (GetEnvironmentVariableW(L"OPENAI_API_KEY", buf, 511) > 0) {
            provider_ = AiProvider::OpenAI;
            modelName_ = L"gpt-4o-mini";
            apiKey_ = buf;
        } else if (GetEnvironmentVariableW(L"ANTHROPIC_API_KEY", buf, 511) > 0) {
            provider_ = AiProvider::Anthropic;
            modelName_ = L"claude-sonnet-4-20250514";
            apiKey_ = buf;
        }
    }
}

void AssistantEngine::SaveSecretConfig() {
    std::wstring path = GetDataDir() + L"\\ai_secret.dat";
    std::wstring plain = std::to_wstring(static_cast<int>(provider_)) + L"\n" + modelName_ + L"\n" + apiKey_ + L"\n" + (handsEnabled_ ? L"1" : L"0");
    std::string u8 = WideToUtf8(plain);
    DATA_BLOB inb{static_cast<DWORD>(u8.size()), reinterpret_cast<BYTE*>(u8.data())};
    DATA_BLOB outb{};
    if (CryptProtectData(&inb, L"FluidicIslandAI", nullptr, nullptr, nullptr, 0, &outb) && outb.pbData) {
        std::ofstream out(fs::path(path), std::ios::binary | std::ios::trunc);
        if (out) out.write(reinterpret_cast<const char*>(outb.pbData), outb.cbData);
        LocalFree(outb.pbData);
    }
}

void AssistantEngine::SetConfig(AiProvider provider, const std::wstring& modelName, const std::wstring& apiKey) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        provider_ = provider;
        if (!modelName.empty()) modelName_ = modelName;
        apiKey_ = TrimW(apiKey);
    }
    SaveSecretConfig();
    NotifyChanged();
}

void AssistantEngine::CycleProvider() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        int next = (static_cast<int>(provider_) + 1) % 4;
        provider_ = static_cast<AiProvider>(next);
        if (provider_ == AiProvider::Gemini) modelName_ = L"gemini-2.5-flash";
        else if (provider_ == AiProvider::OpenAI) modelName_ = L"gpt-4o-mini";
        else if (provider_ == AiProvider::Anthropic) modelName_ = L"claude-sonnet-4-20250514";
        else modelName_ = L"llama3.2";
    }
    SaveSecretConfig();
    NotifyChanged();
}

bool AssistantEngine::ImportKeyFromClipboard(HWND hwnd) {
    std::wstring txt;
    if (OpenClipboard(hwnd)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
            if (p) { txt = TrimW(p); GlobalUnlock(h); }
        }
        CloseClipboard();
    }
    if (txt.size() < 12) {
        if (cb_.showToast) cb_.showToast(L"Copy API key to clipboard first");
        return false;
    }
    AiProvider detected = provider_;
    std::wstring model = modelName_;
    if (txt.rfind(L"AIza", 0) == 0) {
        detected = AiProvider::Gemini;
        model = L"gemini-2.5-flash";
    } else if (txt.rfind(L"sk-ant-", 0) == 0) {
        detected = AiProvider::Anthropic;
        model = L"claude-sonnet-4-20250514";
    } else if (txt.rfind(L"sk-", 0) == 0) {
        detected = AiProvider::OpenAI;
        model = L"gpt-4o-mini";
    }
    SetConfig(detected, model, txt);
    if (cb_.showToast) cb_.showToast(L"Key saved (DPAPI encrypted)");
    return true;
}

void AssistantEngine::SetHandsEnabled(bool on) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        handsEnabled_ = on;
        if (!on && overlay_) overlay_->SetHandsGlow(false);
    }
    SaveSecretConfig();
    NotifyChanged();
}

void AssistantEngine::SetVoiceReply(bool on) {
    std::lock_guard<std::mutex> lk(mu_);
    voiceReply_ = on;
}

AssistantSnapshot AssistantEngine::GetSnapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    AssistantSnapshot s;
    s.phase = phase_;
    s.provider = provider_;
    s.modelName = modelName_;
    s.hasKey = (!apiKey_.empty() || provider_ == AiProvider::OllamaLocal);
    s.handsEnabled = handsEnabled_;
    s.voiceReply = voiceReply_;
    s.voiceLevel = voiceLevel_;
    s.lastPrompt = lastPrompt_;
    s.lastReply = lastReply_;
    s.lastAction = lastAction_;
    s.askFirst = askFirst_;
    s.coach = coach_;
    return s;
}

// --- Zero-Key Local Reflexes (< 5ms) ---
bool AssistantEngine::TryLocalReflex(const std::wstring& input, std::wstring& outOutcome) {
    std::wstring lc = ToLowerW(TrimW(input));
    if (lc.empty()) return false;

    auto contains = [&](const wchar_t* kw) { return lc.find(kw) != std::wstring::npos; };

    if (contains(L"download")) { OpenKnownFolder(FOLDERID_Downloads); outOutcome = L"Opened Downloads"; return true; }
    if (contains(L"document")) { OpenKnownFolder(FOLDERID_Documents); outOutcome = L"Opened Documents"; return true; }
    if (contains(L"desktop")) { OpenKnownFolder(FOLDERID_Desktop); outOutcome = L"Opened Desktop"; return true; }
    if (contains(L"picture")) { OpenKnownFolder(FOLDERID_Pictures); outOutcome = L"Opened Pictures"; return true; }
    if (contains(L"music folder")) { OpenKnownFolder(FOLDERID_Music); outOutcome = L"Opened Music"; return true; }
    if (contains(L"video folder")) { OpenKnownFolder(FOLDERID_Videos); outOutcome = L"Opened Videos"; return true; }

    if (contains(L"lock pc") || contains(L"lock screen") || contains(L"lock my pc")) {
        LockWorkStation();
        outOutcome = L"Locked PC";
        return true;
    }
    if (contains(L"screenshot") || contains(L"snip")) {
        ShellExecuteW(nullptr, L"open", L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Snipping overlay";
        return true;
    }
    if (contains(L"quieter") || contains(L"volume down") || contains(L"lower volume")) {
        if (cb_.adjustVolume) cb_.adjustVolume(-0.12f);
        outOutcome = L"Volume -12%";
        return true;
    }
    if (contains(L"louder") || contains(L"volume up") || contains(L"turn up")) {
        if (cb_.adjustVolume) cb_.adjustVolume(0.12f);
        outOutcome = L"Volume +12%";
        return true;
    }
    if (contains(L"unmute")) {
        if (cb_.setMute) cb_.setMute(false);
        outOutcome = L"Unmuted audio";
        return true;
    }
    if (contains(L"mute mic") || contains(L"unmute mic")) {
        if (cb_.toggleMicMute) cb_.toggleMicMute();
        outOutcome = L"Toggled microphone";
        return true;
    }
    if (contains(L"mute")) {
        if (cb_.setMute) cb_.setMute(true);
        outOutcome = L"Muted audio";
        return true;
    }
    if (lc == L"play" || lc == L"pause" || contains(L"play pause") || contains(L"resume music")) {
        if (cb_.mediaPlayPause) cb_.mediaPlayPause();
        outOutcome = L"Toggled playback";
        return true;
    }
    if (contains(L"next song") || contains(L"next track") || contains(L"skip song")) {
        if (cb_.mediaNext) cb_.mediaNext();
        outOutcome = L"Next track";
        return true;
    }
    if (contains(L"prev") && (contains(L"song") || contains(L"track"))) {
        if (cb_.mediaPrev) cb_.mediaPrev();
        outOutcome = L"Previous track";
        return true;
    }
    if (contains(L"brightness up") || contains(L"brighter")) {
        if (cb_.adjustBrightness) cb_.adjustBrightness(12);
        outOutcome = L"Brightness +12%";
        return true;
    }
    if (contains(L"brightness down") || contains(L"dimmer")) {
        if (cb_.adjustBrightness) cb_.adjustBrightness(-12);
        outOutcome = L"Brightness -12%";
        return true;
    }
    if (contains(L"snap left")) { SendKeyChord(VK_LWIN, VK_LEFT); outOutcome = L"Snapped window left"; return true; }
    if (contains(L"snap right")) { SendKeyChord(VK_LWIN, VK_RIGHT); outOutcome = L"Snapped window right"; return true; }
    if (contains(L"maximize")) { SendKeyChord(VK_LWIN, VK_UP); outOutcome = L"Maximized window"; return true; }
    if (contains(L"minimize")) { SendKeyChord(VK_LWIN, VK_DOWN); outOutcome = L"Minimized window"; return true; }
    if (contains(L"new tab")) { SendKeyChord(VK_CONTROL, 'T'); outOutcome = L"Opened new tab"; return true; }
    if (contains(L"close tab")) { SendKeyChord(VK_CONTROL, 'W'); outOutcome = L"Closed tab"; return true; }

    if (contains(L"open youtube") || lc == L"youtube") {
        LaunchTargetToFront(L"https://www.youtube.com", L"browser");
        outOutcome = L"Opened YouTube";
        return true;
    }
    if (contains(L"open gmail") || contains(L"check gmail")) {
        LaunchTargetToFront(L"https://mail.google.com", L"browser");
        outOutcome = L"Opened Gmail";
        return true;
    }
    if (contains(L"open notepad") || lc == L"notepad") {
        LaunchTargetToFront(L"notepad.exe", L"notepad");
        outOutcome = L"Opened Notepad";
        return true;
    }
    if (contains(L"calculator") || lc == L"calc") {
        LaunchTargetToFront(L"calc.exe", L"calculator");
        outOutcome = L"Opened Calculator";
        return true;
    }
    if (contains(L"open settings") || contains(L"windows settings")) {
        LaunchTargetToFront(L"ms-settings:", L"settings");
        outOutcome = L"Opened Windows Settings";
        return true;
    }
    if (contains(L"open browser") || contains(L"open chrome") || contains(L"open brave")) {
        std::wstring b = contains(L"chrome") ? L"chrome.exe" : L"brave.exe";
        LaunchTargetToFront(b, contains(L"chrome") ? L"chrome" : L"brave");
        outOutcome = L"Opened Browser";
        return true;
    }
    if (lc.rfind(L"search ", 0) == 0 || lc.rfind(L"google ", 0) == 0) {
        size_t sp = input.find(L' ');
        std::wstring q = (sp != std::wstring::npos) ? TrimW(input.substr(sp + 1)) : L"";
        if (!q.empty()) {
            LaunchTargetToFront(L"https://www.google.com/search?q=" + UrlEncodeW(q), L"browser");
            outOutcome = L"Searched: " + q;
            return true;
        }
    }
    if (contains(L"timer")) {
        double mins = 25.0;
        for (size_t i = 0; i < lc.size(); ++i) {
            if (iswdigit(lc[i])) {
                int v = _wtoi(lc.c_str() + i);
                if (v > 0 && v <= 240) { mins = static_cast<double>(v); break; }
            }
        }
        if (cb_.startTimer) cb_.startTimer(mins);
        outOutcome = L"Started " + std::to_wstring(static_cast<int>(mins)) + L"m timer";
        return true;
    }
    if (contains(L"where did i leave off") || contains(L"last time") || contains(L"diary")) {
        if (vault_) {
            auto d = vault_->GetRecentDiary(4);
            if (d.empty()) {
                outOutcome = L"Diary empty so far — ask or run anything to start logging.";
            } else {
                outOutcome = L"Recent: ";
                for (size_t i = 0; i < d.size(); ++i) {
                    if (i) outOutcome += L" · ";
                    outOutcome += d[i].timeStr + L" " + d[i].prompt;
                }
            }
            return true;
        }
    }
    if (contains(L"check my work") || contains(L"red pen")) {
        TriggerRedPenCheck();
        outOutcome = L"Checking screen work with Red Pen...";
        return true;
    }
    if (contains(L"coach me on speaking") || contains(L"speaking practice")) {
        StartCoach(0, 3);
        outOutcome = L"Started 3m Speaking Practice";
        return true;
    }

    // Port of companion/src/reflex/soundslike.js: fuzzy match "open/launch/start <app>"
    static const wchar_t* kOpenVerbs[] = {L"open up ", L"pull up ", L"bring up ", L"switch to ", L"launch ", L"start ", L"open "};
    std::wstring target;
    for (const wchar_t* v : kOpenVerbs) {
        size_t pos = lc.find(v);
        if (pos != std::wstring::npos && pos < 20) {
            target = TrimW(lc.substr(pos + wcslen(v)));
            break;
        }
    }
    if (!target.empty()) {
        // Strip trailing "for me", "please", "now", "app"
        for (const wchar_t* tail : {L" please", L" app", L" now", L" for me", L".", L"!", L"?"}) {
            size_t tlen = wcslen(tail);
            if (target.size() > tlen && target.compare(target.size() - tlen, tlen, tail) == 0) {
                target = TrimW(target.substr(0, target.size() - tlen));
            }
        }
        struct BuiltinApp { const wchar_t* alias; const wchar_t* cmd; const wchar_t* label; };
        static const BuiltinApp kApps[] = {
            {L"spotify", L"spotify:", L"Spotify"},
            {L"brave", L"brave.exe", L"Brave"},
            {L"chrome", L"chrome.exe", L"Chrome"},
            {L"edge", L"msedge.exe", L"Edge"},
            {L"discord", L"discord:", L"Discord"},
            {L"whatsapp", L"whatsapp:", L"WhatsApp"},
            {L"vscode", L"code", L"VS Code"},
            {L"visualstudiocode", L"code", L"VS Code"},
            {L"explorer", L"explorer.exe", L"File Explorer"},
            {L"taskmanager", L"taskmgr.exe", L"Task Manager"},
            {L"terminal", L"wt.exe", L"Terminal"},
            {L"cmd", L"cmd.exe", L"Command Prompt"},
            {L"paint", L"mspaint.exe", L"Paint"},
            {L"word", L"winword.exe", L"Word"},
            {L"excel", L"excel.exe", L"Excel"},
            {L"powerpoint", L"powerpnt.exe", L"PowerPoint"},
        };
        auto squash = [](const std::wstring& s) {
            std::wstring o;
            for (wchar_t c : s) if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) o.push_back(c);
            return o;
        };
        auto levDist = [](const std::wstring& a, const std::wstring& b) {
            size_t m = a.size(), n = b.size();
            std::vector<size_t> prev(n + 1), cur(n + 1);
            for (size_t j = 0; j <= n; ++j) prev[j] = j;
            for (size_t i = 1; i <= m; ++i) {
                cur[0] = i;
                for (size_t j = 1; j <= n; ++j) {
                    size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
                    cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
                }
                prev.swap(cur);
            }
            return prev[n];
        };
        std::wstring sqT = squash(target);
        double bestScore = 0.0;
        const BuiltinApp* bestApp = nullptr;
        if (sqT.size() >= 3) {
            for (const auto& ap : kApps) {
                std::wstring sqA = ap.alias;
                size_t mx = std::max(sqT.size(), sqA.size());
                double sim = 1.0 - static_cast<double>(levDist(sqT, sqA)) / static_cast<double>(mx);
                if (sim > bestScore) { bestScore = sim; bestApp = &ap; }
            }
        }
        if (bestApp && bestScore >= 0.60) {
            LaunchTargetToFront(bestApp->cmd, bestApp->alias);
            outOutcome = std::wstring(L"Opened ") + bestApp->label;
            return true;
        }
    }
    return false;
}

// --- WASAPI Shared Mode 16kHz Mono Capture (supports Bluetooth HFP + Intel SST natively) ---
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

void AssistantEngine::WasapiCaptureThread() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool wasapiRan = false;
    {
        ComPtr<IMMDeviceEnumerator> en;
        if (SUCCEEDED(CoCreateInstance(__uuidof(IMMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.Put()))) && en) {
            ComPtr<IMMDevice> dev;
            if (FAILED(en->GetDefaultAudioEndpoint(eCapture, eConsole, dev.Put())) || !dev) {
                en->GetDefaultAudioEndpoint(eCapture, eCommunications, dev.Put());
            }
            if (dev) {
                ComPtr<IAudioClient> ac;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.Put()))) && ac) {
                    WAVEFORMATEX wfx{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
                    if (SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                                 10000000, 0, &wfx, nullptr))) {
                        ComPtr<IAudioCaptureClient> cap;
                        if (SUCCEEDED(ac->GetService(IID_PPV_ARGS(cap.Put()))) && cap) {
                            ac->Start();
                            wasapiRan = true;
                            while (!shuttingDown_) {
                                if (WaitForSingleObject(waveStopEv_, 10) == WAIT_OBJECT_0) break;
                                {
                                    std::lock_guard<std::mutex> lk(audioMu_);
                                    if (!capturing_) break;
                                }
                                UINT32 pkt = 0;
                                while (SUCCEEDED(cap->GetNextPacketSize(&pkt)) && pkt > 0) {
                                    BYTE* data = nullptr;
                                    UINT32 nf = 0;
                                    DWORD fl = 0;
                                    if (FAILED(cap->GetBuffer(&data, &nf, &fl, nullptr, nullptr))) break;
                                    if (nf > 0) {
                                        std::lock_guard<std::mutex> lk(audioMu_);
                                        if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                                            const int16_t* s = reinterpret_cast<const int16_t*>(data);
                                            pcmSamples_.insert(pcmSamples_.end(), s, s + nf);
                                            double sumSq = 0.0;
                                            for (UINT32 j = 0; j < nf; ++j) sumSq += static_cast<double>(s[j]) * s[j];
                                            float rms = static_cast<float>(std::sqrt(sumSq / std::max<UINT32>(1, nf)) / 600.0);
                                            voiceLevel_ = std::clamp(rms, 0.06f, 1.0f);
                                        } else {
                                            pcmSamples_.insert(pcmSamples_.end(), nf, 0);
                                            voiceLevel_ = 0.05f;
                                        }
                                    }
                                    cap->ReleaseBuffer(nf);
                                }
                            }
                            ac->Stop();
                        }
                    }
                }
            }
        }
    }
    if (!wasapiRan && waveInGetNumDevs() > 0) {
        // Legacy waveIn fallback only if WASAPI failed to initialize
        WAVEFORMATEX wfx{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
        HWAVEIN hwi = nullptr;
        if (waveInOpen(&hwi, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR && hwi) {
            std::vector<int16_t> bufs[2];
            WAVEHDR hdrs[2]{};
            for (int i = 0; i < 2; ++i) {
                bufs[i].assign(800, 0);
                hdrs[i].lpData = reinterpret_cast<LPSTR>(bufs[i].data());
                hdrs[i].dwBufferLength = 1600;
                waveInPrepareHeader(hwi, &hdrs[i], sizeof(WAVEHDR));
                waveInAddBuffer(hwi, &hdrs[i], sizeof(WAVEHDR));
            }
            waveInStart(hwi);
            while (!shuttingDown_ && WaitForSingleObject(waveStopEv_, 35) != WAIT_OBJECT_0) {
                std::lock_guard<std::mutex> lk(audioMu_);
                if (!capturing_) break;
                for (int i = 0; i < 2; ++i) {
                    if (hdrs[i].dwFlags & WHDR_DONE) {
                        size_t n = hdrs[i].dwBytesRecorded / 2;
                        if (n > 0) pcmSamples_.insert(pcmSamples_.end(), bufs[i].data(), bufs[i].data() + n);
                        hdrs[i].dwBytesRecorded = 0;
                        waveInAddBuffer(hwi, &hdrs[i], sizeof(WAVEHDR));
                    }
                }
            }
            waveInStop(hwi); waveInReset(hwi);
            for (int i = 0; i < 2; ++i) waveInUnprepareHeader(hwi, &hdrs[i], sizeof(WAVEHDR));
            waveInClose(hwi);
        }
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
}

bool AssistantEngine::StartWaveCapture(AssistantEngine* self) {
    HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEv) return false;
    {
        std::lock_guard<std::mutex> lk(self->audioMu_);
        self->pcmSamples_.clear();
        self->waveStopEv_ = stopEv;
        self->capturing_ = true;
    }
    self->waveThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<AssistantEngine*>(p)->WasapiCaptureThread();
        return 0;
    }, self, 0, nullptr);
    if (!self->waveThread_) {
        std::lock_guard<std::mutex> lk(self->audioMu_);
        self->capturing_ = false;
        CloseHandle(self->waveStopEv_);
        self->waveStopEv_ = nullptr;
        return false;
    }
    return true;
}

void AssistantEngine::StopAudioCaptureAndRun(bool cancel) {
    HANDLE stopEv = nullptr;
    HANDLE th = nullptr;
    bool dictMode = false;
    std::vector<int16_t> samples;
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (!capturing_) return;
        capturing_ = false;
        stopEv = waveStopEv_;
        th = waveThread_;
        waveStopEv_ = nullptr;
        waveThread_ = nullptr;
        dictMode = captureDictation_;
    }
    if (stopEv) SetEvent(stopEv);
    if (th) {
        WaitForSingleObject(th, 500);
        CloseHandle(th);
    }
    if (stopEv) CloseHandle(stopEv);

    {
        std::lock_guard<std::mutex> lk(audioMu_);
        samples = std::move(pcmSamples_);
        pcmSamples_.clear();
    }
    voiceLevel_ = 0.0f;
    if (cancel || samples.size() < 2400) {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Idle;
        NotifyChanged();
        return;
    }

    // Gentle auto-gain boost so quiet Bluetooth HFP (-37dB) & laptop mic arrays feed Whisper clearly
    int16_t peak = 0;
    for (int16_t v : samples) {
        int16_t av = (v < 0) ? (v == -32768 ? 32767 : -v) : v;
        if (av > peak) peak = av;
    }
    if (peak > 15 && peak < 14000) {
        float gain = std::min(32.0f, 18000.0f / static_cast<float>(peak));
        for (auto& v : samples) {
            int32_t scaled = static_cast<int32_t>(std::lround(v * gain));
            v = static_cast<int16_t>(std::clamp(scaled, -32767, 32767));
        }
    }

    // Trim leading/trailing dead air (> 120ms pad kept) to halve Whisper decode latency!
    if (samples.size() > 6400) {
        size_t firstSpeech = samples.size(), lastSpeech = 0;
        for (size_t i = 0; i < samples.size(); ++i) {
            int32_t av = samples[i] < 0 ? -static_cast<int32_t>(samples[i]) : static_cast<int32_t>(samples[i]);
            if (av > 750) {
                if (firstSpeech == samples.size()) firstSpeech = i;
                lastSpeech = i;
            }
        }
        if (firstSpeech < lastSpeech) {
            size_t lo = (firstSpeech > 1920) ? (firstSpeech - 1920) : 0;
            size_t hi = std::min(samples.size(), lastSpeech + 1920);
            if (hi - lo >= 3200) {
                samples.assign(samples.begin() + static_cast<ptrdiff_t>(lo),
                               samples.begin() + static_cast<ptrdiff_t>(hi));
            }
        }
    }

    // Append tiny 150ms silence tail cleanly
    samples.insert(samples.end(), 2400, 0);

    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Thinking;
        lastAction_ = dictMode ? L"Transcribing dictation..." : L"Listening finished...";
    }
    NotifyChanged();

    std::thread([this, pcm = std::move(samples), dictMode]() mutable {
        HandleAudioFinished(std::move(pcm), dictMode);
    }).detach();
}

bool AssistantEngine::IsCapturing() const {
    return capturing_;
}

void AssistantEngine::BeginHoldVoiceAsk() {
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (capturing_) return;
    }
    ToggleVoiceAsk();
}

void AssistantEngine::BeginHoldDictation() {
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (capturing_) return;
    }
    ToggleDictation();
}

void AssistantEngine::ToggleVoiceAsk() {
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (capturing_) {
            // Stop & submit
            goto stopNow;
        }
    }
    captureDictation_ = false;
    if (StartWaveCapture(this)) {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Listening;
        lastPrompt_ = L"Voice Mic Active";
        lastReply_ = L"Listening... speak your command, then click 'Send Mic' or press Ctrl+Alt+V.";
        lastAction_ = L"Listening... (click Send Mic or Ctrl+Alt+V)";
        if (cb_.showToast) cb_.showToast(L"Listening...");
    } else {
        if (cb_.showToast) cb_.showToast(L"No microphone detected");
    }
    NotifyChanged();
    return;
stopNow:
    StopAudioCaptureAndRun(false);
}

void AssistantEngine::ToggleDictation() {
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (capturing_) goto stopDict;
    }
    {
        bool isPwd = false;
        HWND fg = nullptr;
        if (!ScreenOverlay::IsFocusedElementEditable(isPwd, fg)) {
            if (cb_.showToast) cb_.showToast(isPwd ? L"Blocked: password field" : L"Focus an editable text box first");
            return;
        }
    }
    captureDictation_ = true;
    if (StartWaveCapture(this)) {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Dictating;
        lastAction_ = L"Dictating... (Ctrl+Alt+D to paste)";
        if (cb_.showToast) cb_.showToast(L"Dictating...");
    } else {
        if (cb_.showToast) cb_.showToast(L"No microphone detected");
    }
    NotifyChanged();
    return;
stopDict:
    StopAudioCaptureAndRun(false);
}

bool AssistantEngine::PasteDictationText(const std::wstring& text) {
    if (text.empty()) return false;
    bool isPwd = false;
    HWND fg = nullptr;
    if (!ScreenOverlay::IsFocusedElementEditable(isPwd, fg)) return false;

    // Preserve previous clipboard text safely
    std::wstring prevClip;
    bool hadPrev = false;
    if (OpenClipboard(nullptr)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
            if (p) { prevClip = p; hadPrev = true; GlobalUnlock(h); }
        }
        EmptyClipboard();
        size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (g) {
            void* dst = GlobalLock(g);
            if (dst) { std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t)); static_cast<wchar_t*>(dst)[text.size()] = L'\0'; GlobalUnlock(g); }
            SetClipboardData(CF_UNICODETEXT, g);
        }
        CloseClipboard();
    }

    Sleep(30);
    wchar_t cls[64]{};
    if (fg) GetClassNameW(fg, cls, 64);
    bool isTerm = (_wcsicmp(cls, L"ConsoleWindowClass") == 0 || _wcsicmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0);
    if (isTerm) {
        SendUnicodeString(text);
    } else {
        SendKeyChord(VK_CONTROL, 'V');
    }
    Sleep(80);

    if (hadPrev && OpenClipboard(nullptr)) {
        EmptyClipboard();
        size_t bytes = (prevClip.size() + 1) * sizeof(wchar_t);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (g) {
            void* dst = GlobalLock(g);
            if (dst) { std::memcpy(dst, prevClip.data(), prevClip.size() * sizeof(wchar_t)); static_cast<wchar_t*>(dst)[prevClip.size()] = L'\0'; GlobalUnlock(g); }
            SetClipboardData(CF_UNICODETEXT, g);
        }
        CloseClipboard();
    }
    return true;
}

void AssistantEngine::HandleAudioFinished(std::vector<int16_t> samples, bool dictationMode) {
    std::wstring transcript;
    std::wstring wErr;

    // 1. Primary: Local Nūs Whisper (whisper-server / whisper-cli, zero API key!)
    if (whisper_.IsAvailable()) {
        whisper_.TranscribePcm16(samples, dictationMode, transcript, wErr);
    }

    // 2. Cloud fallback if local Whisper missing or failed
    AiProvider prv;
    std::wstring key;
    { std::lock_guard<std::mutex> lk(mu_); prv = provider_; key = apiKey_; }
    if (transcript.empty() && !key.empty() && prv != AiProvider::OllamaLocal) {
        auto wavBytes = BuildWavFromPcm16(samples, 16000);
        if (prv == AiProvider::OpenAI) {
            std::string t8;
            if (HttpPostMultipartAudioOpenAI(key, wavBytes, t8)) transcript = TrimW(Utf8ToWide(t8));
        } else if (prv == AiProvider::Gemini) {
            CallAiTextOrVision(L"Transcribe this audio verbatim. Output ONLY the exact spoken words cleanly punctuated, with no commentary.",
                               L"Transcribe audio.", nullptr, nullptr, &wavBytes, "audio/wav", transcript);
            transcript = TrimW(transcript);
        }
    }

    if (dictationMode) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            if (!transcript.empty()) {
                lastPrompt_ = L"[Dictated]";
                lastReply_ = transcript;
            }
        }
        if (!transcript.empty()) {
            if (PasteDictationText(transcript)) {
                if (cb_.showToast) cb_.showToast(L"Pasted dictation");
            } else {
                if (cb_.showToast) cb_.showToast(L"Dictation ready (focus text box)");
            }
        } else {
            if (cb_.showToast) cb_.showToast(wErr == L"whisper_not_installed" ? L"Install Whisper in AI -> Setup" : L"No speech heard");
        }
        NotifyChanged();
        return;
    }

    if (!transcript.empty()) {
        std::wstring reflexOut;
        if (TryLocalReflex(transcript, reflexOut)) {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastPrompt_ = transcript;
            lastReply_ = reflexOut;
            lastAction_ = reflexOut;
            if (vault_) vault_->AppendDiary(transcript, reflexOut);
            NotifyChanged();
            return;
        }
        if (key.empty() && prv != AiProvider::OllamaLocal) {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastPrompt_ = transcript;
            lastReply_ = L"Heard: \"" + transcript + L"\" — Paste a Gemini/OpenAI/Claude key in AI -> Setup & Keys for full AI answers.";
            NotifyChanged();
            return;
        }
        SubmitAsk(transcript);
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Idle;
        if (wErr == L"too_quiet") lastReply_ = L"Mic was too quiet or muted — check microphone input.";
        else if (wErr == L"whisper_not_installed" && key.empty()) {
            lastReply_ = L"Installing offline Whisper model... check AI -> Setup & Keys.";
            whisper_.EnsureInstalledAsync(nullptr);
        } else {
            lastReply_ = L"Didn't catch clear words — hold Ctrl+Alt and speak naturally.";
        }
        NotifyChanged();
    }
}

bool AssistantEngine::CallAiTextOrVision(const std::wstring& systemPrompt, const std::wstring& userPrompt,
                                         const std::vector<uint8_t>* imageBytes, const char* imageMime,
                                         const std::vector<uint8_t>* audioBytes, const char* audioMime,
                                         std::wstring& outResponse) {
    outResponse.clear();
    AiProvider prv;
    std::wstring model, key;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prv = provider_;
        model = modelName_;
        key = apiKey_;
    }

    if (prv != AiProvider::OllamaLocal && key.empty()) {
        outResponse = L"No API key configured. Copy your Gemini/OpenAI/Anthropic key and click 'Paste Key' in AI -> Setup (local reflexes still work!).";
        return false;
    }

    std::string resp;
    DWORD status = 0;
    bool ok = false;

    if (prv == AiProvider::Gemini) {
        std::wstring path = L"/v1beta/models/" + model + L":generateContent?key=" + key;
        std::string parts = "{\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (imageBytes && !imageBytes->empty() && imageMime) {
            parts += ",{\"inlineData\":{\"mimeType\":\"" + std::string(imageMime) + "\",\"data\":\"" + Base64Encode(imageBytes->data(), imageBytes->size()) + "\"}}";
        }
        if (audioBytes && !audioBytes->empty() && audioMime) {
            parts += ",{\"inlineData\":{\"mimeType\":\"" + std::string(audioMime) + "\",\"data\":\"" + Base64Encode(audioBytes->data(), audioBytes->size()) + "\"}}";
        }
        std::string payload = "{\"systemInstruction\":{\"parts\":[{\"text\":\"" + JsonEscapeUtf8(WideToUtf8(systemPrompt)) +
                              "\"}]},\"contents\":[{\"parts\":[" + parts + "]}],\"generationConfig\":{\"temperature\":0.3}}";
        ok = HttpPostJson(L"generativelanguage.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true, path, L"", payload, resp, status);
        if (ok) {
            std::string txt;
            if (ExtractJsonStringField(resp, "text", txt)) outResponse = Utf8ToWide(txt);
        }
    } else if (prv == AiProvider::OpenAI) {
        std::string content = "[{\"type\":\"text\",\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (imageBytes && !imageBytes->empty() && imageMime) {
            content += ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:" + std::string(imageMime) + ";base64," + Base64Encode(imageBytes->data(), imageBytes->size()) + "\"}}";
        }
        content += "]";
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(model)) + "\",\"messages\":[{\"role\":\"system\",\"content\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\"},{\"role\":\"user\",\"content\":" + content + "}]}";
        ok = HttpPostJson(L"api.openai.com", INTERNET_DEFAULT_HTTPS_PORT, true, L"/v1/chat/completions",
                          L"Authorization: Bearer " + key + L"\r\n", payload, resp, status);
        if (ok) {
            std::string txt;
            if (ExtractJsonStringField(resp, "content", txt)) outResponse = Utf8ToWide(txt);
        }
    } else if (prv == AiProvider::Anthropic) {
        std::string content = "[{\"type\":\"text\",\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (imageBytes && !imageBytes->empty() && imageMime) {
            content += ",{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"" + std::string(imageMime) + "\",\"data\":\"" + Base64Encode(imageBytes->data(), imageBytes->size()) + "\"}}";
        }
        content += "]";
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(model)) + "\",\"max_tokens\":600,\"system\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\",\"messages\":[{\"role\":\"user\",\"content\":" + content + "}]}";
        ok = HttpPostJson(L"api.anthropic.com", INTERNET_DEFAULT_HTTPS_PORT, true, L"/v1/messages",
                          L"x-api-key: " + key + L"\r\nanthropic-version: 2023-06-01\r\n", payload, resp, status);
        if (ok) {
            std::string txt;
            if (ExtractJsonStringField(resp, "text", txt)) outResponse = Utf8ToWide(txt);
        }
    } else {
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(model)) + "\",\"stream\":false,\"messages\":[{\"role\":\"system\",\"content\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}]}";
        ok = HttpPostJson(L"127.0.0.1", 11434, false, L"/api/chat", L"", payload, resp, status);
        if (ok) {
            std::string txt;
            if (ExtractJsonStringField(resp, "content", txt)) outResponse = Utf8ToWide(txt);
        }
    }

    if (!ok && outResponse.empty()) {
        std::string err;
        if (ExtractJsonStringField(resp, "message", err)) outResponse = Utf8ToWide(err);
        else outResponse = L"AI request failed (HTTP " + std::to_wstring(status) + L").";
    }
    return ok && !outResponse.empty();
}

void AssistantEngine::SubmitAsk(const std::wstring& text) {
    std::wstring clean = TrimW(text);
    if (clean.empty()) return;

    {
        std::lock_guard<std::mutex> lk(mu_);
        lastPrompt_ = clean;
        lastCommandHistory_.push_back(clean);
        if (lastCommandHistory_.size() > 8) lastCommandHistory_.erase(lastCommandHistory_.begin());
    }

    // 1. Instant local reflex check
    std::wstring reflexOut;
    if (TryLocalReflex(clean, reflexOut)) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastReply_ = reflexOut;
            lastAction_ = reflexOut;
        }
        if (vault_) vault_->AppendDiary(clean, reflexOut);
        if (cb_.showToast) cb_.showToast(reflexOut);
        NotifyChanged();
        return;
    }

    // 2. Async AI + Vault RAG + Optional Hands Planning
    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Thinking;
        lastAction_ = L"Thinking...";
    }
    NotifyChanged();

    std::thread([this, clean]() {
        std::wstring vaultCtx = vault_ ? vault_->BuildPromptContext(clean) : L"";
        bool handsOn = false;
        bool isCoach = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            handsOn = handsEnabled_;
            isCoach = coach_.active;
        }

        std::wstring sysPrompt;
        if (isCoach) {
            sysPrompt = L"You are Nūs-style speaking coach inside FluidicIsland. Reply concisely in format:\nSTRENGTH|<one exact thing the speaker did well>\nTIP|<one practical suggestion for next try>\n<short conversational prompt>";
        } else if (handsOn) {
            sysPrompt = L"You are FluidicIsland AI assistant with desktop Hands enabled. Answer concisely in 1-3 short sentences. "
                        L"ONLY if the user clearly wants desktop automation (opening/typing/clicking), append step lines at the end:\n"
                        L"ACTION|open|<app or https url>\nACTION|type|<text>|<target_label>\nACTION|key|<ENTER|TAB|CTRL+T|CTRL+V>";
        } else {
            sysPrompt = L"You are FluidicIsland AI, a crisp local-first Windows assistant. Use the supplied Vault/Deadline context when relevant. Reply concisely in 2-4 crisp sentences.";
        }

        std::wstring userPrompt = clean;
        if (!vaultCtx.empty()) userPrompt += L"\n\n[Local Vault Context]\n" + vaultCtx;

        std::wstring answer;
        bool ok = CallAiTextOrVision(sysPrompt, userPrompt, nullptr, nullptr, nullptr, nullptr, answer);

        std::vector<HandsStep> steps;
        std::wstring displayReply;
        std::wstringstream ss(answer);
        std::wstring line;
        while (std::getline(ss, line)) {
            std::wstring tl = TrimW(line);
            if (handsOn && tl.rfind(L"ACTION|", 0) == 0) {
                std::vector<std::wstring> f;
                size_t p = 0;
                while (p <= tl.size()) {
                    size_t q = tl.find(L'|', p);
                    if (q == std::wstring::npos) { f.push_back(tl.substr(p)); break; }
                    f.push_back(tl.substr(p, q - p));
                    p = q + 1;
                }
                if (f.size() >= 3) {
                    HandsStep hs;
                    hs.kind = ToLowerW(f[1]);
                    hs.arg1 = f[2];
                    if (f.size() >= 4) hs.arg2 = f[3];
                    steps.push_back(std::move(hs));
                }
            } else {
                if (!displayReply.empty()) displayReply += L"\n";
                displayReply += tl;
            }
        }
        if (displayReply.empty()) displayReply = answer;

        {
            std::lock_guard<std::mutex> lk(mu_);
            lastReply_ = displayReply;
            if (isCoach) {
                size_t sp = displayReply.find(L"STRENGTH|");
                size_t tp = displayReply.find(L"TIP|");
                if (sp != std::wstring::npos) coach_.lastStrength = TrimW(displayReply.substr(sp + 9, (tp > sp && tp != std::wstring::npos) ? tp - sp - 9 : 80));
                if (tp != std::wstring::npos) coach_.lastTip = TrimW(displayReply.substr(tp + 4, 120));
            }
            if (steps.empty() || !ok) {
                phase_ = AssistantPhase::Idle;
                lastAction_ = ok ? L"Answered" : L"Error";
            }
        }
        if (vault_ && ok) vault_->AppendDiary(clean, displayReply.substr(0, std::min<size_t>(displayReply.size(), 90)));

        if (ok && !steps.empty() && handsOn) {
            std::lock_guard<std::mutex> lk(mu_);
            RunHandsPlanLocked(std::move(steps), 0);
        } else {
            if (ok && voiceReply_) SpeakTextAsync(displayReply);
        }
        NotifyChanged();
    }).detach();
}

void AssistantEngine::TriggerPointAndAsk(POINT cursorPx) {
    if (!overlay_) return;
    auto insp = std::make_shared<PointInspection>();
    if (!overlay_->InspectAndCapturePoint(cursorPx, notifyHwnd_, *insp)) {
        if (insp->blockedPassword) {
            if (cb_.showToast) cb_.showToast(L"Blocked: password / sensitive field");
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Thinking;
        lastPrompt_ = L"Point-and-Ask (" + (insp->elementName.empty() ? insp->appTitle : insp->elementName) + L")";
        lastAction_ = L"Inspecting screen target...";
    }
    NotifyChanged();

    std::thread([this, insp]() {
        std::wstring sys = L"You are looking at the user's screen around the highlighted UI element. Give:\n"
                           L"TITLE|<2-4 word element title>\nBODY|<clear 1-2 sentence explanation or fix>";
        std::wstring usr = L"App: " + insp->appTitle + L"\nControl under cursor: " + insp->elementName +
                           L"\nExplain what this is and how to fix/use it.";
        std::wstring out;
        bool ok = CallAiTextOrVision(sys, usr, &insp->jpegBytes, "image/jpeg", nullptr, nullptr, out);

        std::wstring title = insp->elementName.empty() ? L"POINT & EXPLAIN" : insp->elementName.substr(0, 26);
        std::wstring body = out;
        size_t tp = out.find(L"TITLE|");
        size_t bp = out.find(L"BODY|");
        if (tp != std::wstring::npos && bp != std::wstring::npos && bp > tp) {
            title = TrimW(out.substr(tp + 6, bp - tp - 6));
            body = TrimW(out.substr(bp + 5));
        }

        // Check Fading Guides mastery level
        int fadeMode = 0;
        if (vault_) {
            auto guides = vault_->GetGuides();
            for (const auto& g : guides) {
                if (!g.targetHint.empty() && ToLowerW(title).find(ToLowerW(g.targetHint)) != std::wstring::npos) {
                    fadeMode = (g.completions == 0) ? 0 : ((g.completions == 1) ? 1 : 2);
                    break;
                }
            }
        }

        POINT anchor = cb_.getIslandAnchorPx ? cb_.getIslandAnchorPx() : POINT{960, 42};
        if (overlay_ && ok) {
            overlay_->ShowLasso(anchor, insp->targetRectPx, title, body, 0, 0, fadeMode, 11.0f);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastReply_ = body;
            lastAction_ = ok ? L"Lasso active (Esc clears)" : L"Vision needs API key";
            hasLastPoint_ = ok;
            lastPointTitle_ = title;
            lastPointDetail_ = body;
            lastPointHint_ = insp->elementName.empty() ? title : insp->elementName;
        }
        NotifyChanged();
    }).detach();
}

void AssistantEngine::TriggerRedPenCheck() {
    if (!overlay_) return;
    auto jpeg = std::make_shared<std::vector<uint8_t>>();
    RECT rc{};
    bool blockedPwd = false;
    if (!overlay_->CaptureForegroundJpeg(notifyHwnd_, *jpeg, rc, blockedPwd)) {
        if (cb_.showToast) cb_.showToast(blockedPwd ? L"Blocked: password field" : L"Nothing captured");
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Thinking;
        lastPrompt_ = L"Red Pen: Check my work";
        lastAction_ = L"Scanning screen for errors...";
    }
    NotifyChanged();

    std::thread([this, jpeg, rc]() {
        std::wstring sys = L"Review visible math, code, or writing on screen for clear mistakes. Output up to 5 lines:\n"
                           L"PEN|<x01>|<y01>|<w01>|<h01>|<short fix note max 6 words>\n"
                           L"If no mistakes exist, output: CLEAN|No mistakes spotted.";
        std::wstring out;
        bool ok = CallAiTextOrVision(sys, L"Check this work.", jpeg.get(), "image/jpeg", nullptr, nullptr, out);

        std::vector<RedPenMark> marks;
        int rw = std::max(1L, rc.right - rc.left);
        int rh = std::max(1L, rc.bottom - rc.top);
        std::wstringstream ss(out);
        std::wstring line;
        while (std::getline(ss, line)) {
            line = TrimW(line);
            if (line.rfind(L"PEN|", 0) == 0) {
                std::vector<std::wstring> f;
                size_t p = 0;
                while (p <= line.size()) {
                    size_t q = line.find(L'|', p);
                    if (q == std::wstring::npos) { f.push_back(line.substr(p)); break; }
                    f.push_back(line.substr(p, q - p));
                    p = q + 1;
                }
                if (f.size() >= 6) {
                    float x = std::clamp(static_cast<float>(_wtof(f[1].c_str())), 0.02f, 0.90f);
                    float y = std::clamp(static_cast<float>(_wtof(f[2].c_str())), 0.02f, 0.90f);
                    float w = std::clamp(static_cast<float>(_wtof(f[3].c_str())), 0.04f, 0.55f);
                    float h = std::clamp(static_cast<float>(_wtof(f[4].c_str())), 0.02f, 0.16f);
                    RedPenMark mk;
                    mk.rectPx = {
                        rc.left + static_cast<LONG>(x * rw),
                        rc.top + static_cast<LONG>(y * rh),
                        rc.left + static_cast<LONG>((x + w) * rw),
                        rc.top + static_cast<LONG>((y + h) * rh)
                    };
                    mk.note = f[5];
                    marks.push_back(std::move(mk));
                }
            }
        }

        if (overlay_ && !marks.empty()) overlay_->ShowRedPen(marks, 15.0f);

        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            if (!ok) lastReply_ = out;
            else if (marks.empty()) lastReply_ = L"Clean — no obvious mistakes marked.";
            else lastReply_ = L"Red Pen marked " + std::to_wstring(marks.size()) + L" spot(s) on screen (Esc to clear).";
            lastAction_ = lastReply_;
        }
        NotifyChanged();
    }).detach();
}

void AssistantEngine::KeepLastPointGuide() {
    if (!vault_) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (!hasLastPoint_) return;
    vault_->AddOrUpdateGuide(lastPointTitle_, lastPointHint_, {lastPointDetail_});
    if (cb_.showToast) cb_.showToast(L"Saved guide (will fade next time)");
}

void AssistantEngine::SaveLastAsRoutine(const std::wstring& name) {
    if (!vault_) return;
    std::vector<std::wstring> cmds;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (lastCommandHistory_.empty()) return;
        cmds = {lastCommandHistory_.back()};
    }
    std::wstring rName = name.empty() ? (L"Routine · " + cmds[0].substr(0, std::min<size_t>(cmds[0].size(), 18))) : name;
    vault_->AddRoutine(rName, cmds);
    if (cb_.showToast) cb_.showToast(L"Saved routine: " + rName);
    NotifyChanged();
}

void AssistantEngine::RunRoutine(const SavedRoutine& r) {
    if (r.steps.empty()) return;
    for (const auto& st : r.steps) {
        std::wstring out;
        if (!TryLocalReflex(st, out)) {
            SubmitAsk(st);
            break;
        }
    }
    if (cb_.showToast) cb_.showToast(L"Ran routine: " + r.name);
}

void AssistantEngine::RunMorningRoutine() {
    if (!vault_) return;
    vault_->MarkMorningRanToday();
    auto mc = vault_->GetMorningConfig();
    std::wstring brief = L"Good morning. ";
    auto dls = vault_->GetDeadlines();
    int dueOpen = 0;
    for (const auto& d : dls) if (!d.done) dueOpen++;
    brief += std::to_wstring(dueOpen) + L" upcoming deadline(s) in Vault. ";
    if (!mc.steps.empty()) brief += L"Morning routine active.";

    {
        std::lock_guard<std::mutex> lk(mu_);
        lastPrompt_ = L"Morning Routine";
        lastReply_ = brief;
        lastAction_ = L"Morning Brief ready";
    }
    vault_->AppendDiary(L"Morning Routine", brief);
    if (cb_.switchTab) cb_.switchTab(1); // Open AI tab
    NotifyChanged();
}

// --- Phase 4: Hands Automation + Mandatory Ask-First Gate ---
bool AssistantEngine::IsDangerousHandsStep(const HandsStep& st, std::wstring& outReason) {
    std::wstring targetLow = ToLowerW(st.arg1 + L" " + st.arg2);
    if (st.kind == L"click" || st.kind == L"key") {
        static const wchar_t* kDanger[] = {L"send", L"submit", L"post", L"publish", L"delete", L"remove", L"pay", L"checkout", L"confirm", L"transfer", L"email", L"reply", L"enter"};
        for (const wchar_t* d : kDanger) {
            if (targetLow.find(d) != std::wstring::npos) {
                outReason = L"This looks like it sends or submits something.";
                return true;
            }
        }
    }
    if (st.kind == L"type") {
        if (st.arg1.find(L'@') != std::wstring::npos || targetLow.find(L"email") != std::wstring::npos ||
            targetLow.find(L"address") != std::wstring::npos || targetLow.find(L"search") != std::wstring::npos) {
            outReason = L"Typing into an address, email, or search input.";
            return true;
        }
    }
    return false;
}

bool AssistantEngine::ExecuteSingleHandsStep(const HandsStep& st) {
    if (st.kind == L"open") {
        ShellExecuteW(nullptr, L"open", st.arg1.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        Sleep(450);
        return true;
    }
    if (st.kind == L"type") {
        bool isPwd = false;
        HWND fg = nullptr;
        if (!ScreenOverlay::IsFocusedElementEditable(isPwd, fg) || isPwd) return false;
        SendUnicodeString(st.arg1);
        Sleep(120);
        return true;
    }
    if (st.kind == L"key") {
        std::wstring k = ToLowerW(st.arg1);
        if (k == L"enter") SendKeyChord(0, VK_RETURN);
        else if (k == L"tab") SendKeyChord(0, VK_TAB);
        else if (k == L"ctrl+t") SendKeyChord(VK_CONTROL, 'T');
        else if (k == L"ctrl+v") SendKeyChord(VK_CONTROL, 'V');
        else if (k == L"ctrl+s") SendKeyChord(VK_CONTROL, 'S');
        Sleep(150);
        return true;
    }
    if (st.kind == L"wait") {
        Sleep(static_cast<DWORD>(std::clamp(_wtoi(st.arg1.c_str()), 100, 4000)));
        return true;
    }
    return false;
}

void AssistantEngine::RunHandsPlanLocked(std::vector<HandsStep> steps, size_t startIdx) {
    pendingHandsSteps_ = std::move(steps);
    pendingHandsIdx_ = startIdx;
    phase_ = AssistantPhase::HandsWorking;
    if (overlay_) overlay_->SetHandsGlow(true);

    std::thread([this]() {
        while (!shuttingDown_) {
            HandsStep step;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (phase_ != AssistantPhase::HandsWorking || pendingHandsIdx_ >= pendingHandsSteps_.size()) {
                    phase_ = AssistantPhase::Idle;
                    lastAction_ = L"Hands finished";
                    if (overlay_) overlay_->SetHandsGlow(false);
                    break;
                }
                step = pendingHandsSteps_[pendingHandsIdx_];
            }

            std::wstring reason;
            if (IsDangerousHandsStep(step, reason)) {
                std::lock_guard<std::mutex> lk(mu_);
                phase_ = AssistantPhase::AskFirst;
                askFirst_.active = true;
                askFirst_.title = step.kind + L" '" + step.arg1.substr(0, 26) + L"'?";
                askFirst_.reason = reason;
                lastAction_ = L"Ask First: " + askFirst_.title;
                if (overlay_) overlay_->SetHandsGlow(false);
                if (cb_.notifyUi) cb_.notifyUi(L"ASK_FIRST");
                NotifyChanged();
                return;
            }

            ExecuteSingleHandsStep(step);
            {
                std::lock_guard<std::mutex> lk(mu_);
                pendingHandsIdx_++;
            }
        }
        NotifyChanged();
    }).detach();
}

void AssistantEngine::ResolveAskFirst(bool approved) {
    std::vector<HandsStep> steps;
    size_t idx = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!askFirst_.active) return;
        askFirst_.active = false;
        if (!approved) {
            pendingHandsSteps_.clear();
            pendingHandsIdx_ = 0;
            phase_ = AssistantPhase::Idle;
            lastAction_ = L"Ask First declined";
            NotifyChanged();
            return;
        }
        steps = pendingHandsSteps_;
        idx = pendingHandsIdx_;
    }

    // Execute the single approved step immediately without re-gating it
    if (idx < steps.size()) {
        std::thread([this, steps, idx]() mutable {
            if (overlay_) overlay_->SetHandsGlow(true);
            ExecuteSingleHandsStep(steps[idx]);
            std::lock_guard<std::mutex> lk(mu_);
            RunHandsPlanLocked(std::move(steps), idx + 1);
        }).detach();
    }
}

void AssistantEngine::StopAll() {
    StopAudioCaptureAndRun(true);
    if (overlay_) overlay_->ClearAll();
    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Idle;
        askFirst_.active = false;
        pendingHandsSteps_.clear();
        coach_.active = false;
        lastAction_ = L"Stopped";
    }
    NotifyChanged();
}

// --- Speaking Coach ("My growth") ---
void AssistantEngine::StartCoach(int trackIdx, int minutes) {
    static const wchar_t* kTrackPrompts[] = {
        L"Pitch topic: Explain FluidicIsland's best feature in 30 seconds.",
        L"Interview Q: Tell me about a tough technical problem you debugged.",
        L"Storytelling: Describe one moment this week when something clicked.",
        L"Everyday: Explain a concept you love without using jargon."
    };
    {
        std::lock_guard<std::mutex> lk(mu_);
        coach_.active = true;
        coach_.trackIdx = std::clamp(trackIdx, 0, 3);
        coach_.durationMin = std::clamp(minutes, 1, 10);
        coach_.remainingSec = coach_.durationMin * 60.0;
        coach_.lastStrength.clear();
        coach_.lastTip.clear();
        lastPrompt_ = L"Speaking Practice";
        lastReply_ = kTrackPrompts[coach_.trackIdx];
        lastAction_ = L"Hold Mic / Ctrl+Alt+V to speak";
    }
    NotifyChanged();
}

void AssistantEngine::StopCoach() {
    std::lock_guard<std::mutex> lk(mu_);
    coach_.active = false;
    lastAction_ = L"Speaking Practice paused";
    NotifyChanged();
}

void AssistantEngine::Tick(float dtSec) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (coach_.active) {
            coach_.remainingSec = std::max(0.0, coach_.remainingSec - dtSec);
            if (coach_.remainingSec <= 0.0) {
                coach_.active = false;
                lastReply_ = L"Session done. Nice reps — check Strength/Tip above.";
                notify = true;
            }
        }
    }
    if (notify) NotifyChanged();
}

void AssistantEngine::SpeakTextAsync(const std::wstring& text) {
    if (text.empty() || text.size() > 360) return;
    std::thread([text]() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ComPtr<ISpVoice> voice;
        if (SUCCEEDED(CoCreateInstance(kClsidSpVoice, nullptr, CLSCTX_ALL, kIidISpVoice,
                                       reinterpret_cast<void**>(voice.Put()))) && voice) {
            voice->Speak(text.c_str(), SPF_DEFAULT, nullptr);
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }).detach();
}
