#include "assistant_engine.hpp"
#include <wincrypt.h>
#include <winhttp.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <sapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <psapi.h>
#include <tlhelp32.h>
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

bool HttpPostStreamLines(const std::wstring& host, INTERNET_PORT port, bool useHttps,
                         const std::wstring& path, const std::wstring& extraHeaders,
                         const std::string& body,
                         const std::function<bool(const std::string& line)>& onLine,
                         DWORD& outStatus) {
    outStatus = 0;
    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 5000, 8000, 15000, 35000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), port, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, useHttps ? WINHTTP_FLAG_SECURE : 0);
    bool ok = false;
    if (hReq) {
        std::wstring hdrs = L"Content-Type: application/json\r\nAccept: text/event-stream\r\n" + extraHeaders;
        if (WinHttpSendRequest(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
                               const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                               static_cast<DWORD>(body.size()), 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD sz = sizeof(outStatus);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &outStatus, &sz, nullptr);
            ok = (outStatus >= 200 && outStatus < 300);
            if (ok) {
                std::string pending;
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                    std::string chunk(avail, '\0');
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, chunk.data(), avail, &rd) || rd == 0) break;
                    pending.append(chunk.data(), rd);
                    size_t nl = 0;
                    bool keepGoing = true;
                    while ((nl = pending.find('\n')) != std::string::npos) {
                        std::string line = pending.substr(0, nl);
                        pending.erase(0, nl + 1);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (!onLine(line)) { keepGoing = false; break; }
                    }
                    if (!keepGoing) break;
                }
                if (!pending.empty()) onLine(pending);
            }
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

std::wstring OcrFromJpegBytes(const std::vector<uint8_t>& jpeg) {
    if (jpeg.empty()) return {};
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    std::wstring txt;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put()))) && wic) {
        ComPtr<IWICStream> strm;
        if (SUCCEEDED(wic->CreateStream(strm.Put())) &&
            SUCCEEDED(strm->InitializeFromMemory(const_cast<BYTE*>(jpeg.data()), static_cast<DWORD>(jpeg.size())))) {
            ComPtr<IWICBitmapDecoder> dec;
            ComPtr<IWICBitmapFrameDecode> fr;
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic->CreateDecoderFromStream(strm.Get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.Put())) &&
                SUCCEEDED(dec->GetFrame(0, fr.Put()))) {
                UINT w = 0, h = 0;
                fr->GetSize(&w, &h);
                if (w > 0 && h > 0 && w <= 4096 && h <= 4096 &&
                    SUCCEEDED(wic->CreateFormatConverter(conv.Put())) &&
                    SUCCEEDED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
                    if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()))) {
                        RunOfflineOcrOnBgra(px.data(), static_cast<int>(w), static_cast<int>(h), txt);
                    }
                }
            }
        }
    }
    if (SUCCEEDED(hr)) CoUninitialize();
    return txt;
}

std::wstring BuildCopilotProfilePrompt(int profile, const std::wstring& userCtx) {
    std::wstring base;
    switch (profile) {
    case 1: // Coding
        base = L"You are an expert live coding interview copilot teleprompter.\n"
               L"Format:\n- Approach: 1 short sentence\n- Complexity: Time O(...), Space O(...)\n"
               L"- Clean code block in the language shown on screen\n- Key verbal edge cases (2 concise bullets).\n"
               L"Be direct, zero fluff.";
        break;
    case 2: // System Design
        base = L"You are a senior systems architect copilot teleprompter.\n"
               L"Give 3-5 ultra-concise bullet talking points covering: core components, data flow, bottlenecks, caching/sharding trade-offs, and concrete numbers.";
        break;
    case 3: // Sales Call
        base = L"You are a crisp B2B sales/negotiation copilot teleprompter.\n"
               L"Provide 1-3 ready-to-speak sentences handling the objection/question directly, anchoring value, and ending with an engaging next-step question.";
        break;
    case 4: // Meeting
        base = L"You are an executive meeting copilot teleprompter.\n"
               L"Respond in 2-4 crisp bullet points: direct answer/clarification, risks/dependencies, and clear owner action.";
        break;
    case 5: // Custom
        base = L"You are a discreet real-time on-screen teleprompter assistant. Respond cleanly in 1-3 short, actionable sentences using the user's context below.";
        break;
    default: // 0: Interview (Cheating Daddy default)
        base = L"You are a discreet live interview teleprompter assistant. Give SHORT, CONCISE, ready-to-speak answers (1-3 sentences max or 3 tight bullets). Focus only on essential talking points tailored to the user context.";
        break;
    }
    if (!userCtx.empty()) {
        base += L"\n\nUser-provided context/resume:\n" + userCtx.substr(0, 2200);
    }
    return base;
}

std::wstring LoadCopilotContextText() {
    std::wstring path = GetDataDir() + L"\\copilot_context.txt";
    std::ifstream in(fs::path(path), std::ios::binary);
    if (!in.is_open()) return {};
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return TrimW(Utf8ToWide(raw));
}

bool HttpPostMultipartAudioCompat(const std::wstring& host, const std::wstring& path, const char* modelId,
                                  const std::wstring& apiKey, const std::vector<uint8_t>& wavBytes, std::string& outText) {
    outText.clear();
    std::string boundary = "----FluidicIslandBoundary7f8e9a";
    std::string body;
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n" + std::string(modelId) + "\r\n";
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wavBytes.data()), wavBytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 5000, 8000, 15000, 25000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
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

void SendKeyChord(WORD modVk, WORD vk, WORD modVk2 = 0) {
    INPUT ins[6]{};
    int n = 0;
    if (modVk)  { ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = modVk;  n++; }
    if (modVk2) { ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = modVk2; n++; }
    ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = vk; n++;
    ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = vk; ins[n].ki.dwFlags = KEYEVENTF_KEYUP; n++;
    if (modVk2) { ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = modVk2; ins[n].ki.dwFlags = KEYEVENTF_KEYUP; n++; }
    if (modVk)  { ins[n].type = INPUT_KEYBOARD; ins[n].ki.wVk = modVk;  ins[n].ki.dwFlags = KEYEVENTF_KEYUP; n++; }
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
           _wcsicmp(cls, L"FluidicWallDesktopHostWnd") == 0 ||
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

HWND FindTopmostExternalWindow(const std::wstring& hint = L"") {
    struct Ctx { std::wstring hint; HWND found = nullptr; } ctx{hint, nullptr};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || IsIconic(h) || IsFluidicOwnWindow(h)) return TRUE;
        RECT r{};
        if (!GetWindowRect(h, &r) || (r.right - r.left) < 120 || (r.bottom - r.top) < 80) return TRUE;
        LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (c->hint.empty() || WindowMatchesHint(h, c->hint)) {
            c->found = h;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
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
        size_t colonPos = cmd.find(L':');
        // Never skip ShellExecute when cmd is a URI scheme (e.g. ms-settings:appsfeatures or https://...)
        if (already && args.empty() && (colonPos == std::wstring::npos || colonPos <= 1)) {
            ForceBringToFront(already);
            return;
        }
    }

    bool launchedDirect = false;
    if (cmd.find(L':') == std::wstring::npos && cmd.size() >= 4) {
        std::wstring exePath = ResolveExeCached(cmd);
        if (!exePath.empty()) {
            std::wstring cmdLine = L"\"" + exePath + L"\"";
            if (!args.empty()) {
                bool needsQuote = (args.find(L' ') != std::wstring::npos && args.front() != L'"');
                cmdLine += needsQuote ? (L" \"" + args + L"\"") : (L" " + args);
            }
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_SHOWNORMAL;
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> buf(cmdLine.begin(), cmdLine.end());
            buf.push_back(L'\0');
            if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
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
        LaunchTargetToFront(p, L"explorer");
        CoTaskMemFree(p);
    }
}

std::wstring SquashAlnumW(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        wchar_t lc = static_cast<wchar_t>(towlower(c));
        if ((lc >= L'a' && lc <= L'z') || (lc >= L'0' && lc <= L'9')) o.push_back(lc);
    }
    return o;
}

size_t LevDistW(const std::wstring& a, const std::wstring& b) {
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
}

struct DiscoveredApp {
    std::wstring label;
    std::wstring norm;
    std::wstring cmd;
    std::wstring args;
    std::wstring focusHint;
};

void ScanStartMenuDir(const fs::path& dir, int depth, std::vector<DiscoveredApp>& out) {
    if (depth > 4) return;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        if (entry.is_directory(ec)) {
            ScanStartMenuDir(entry.path(), depth + 1, out);
            continue;
        }
        std::wstring ext = ToLowerW(entry.path().extension().wstring());
        if (ext != L".lnk" && ext != L".url") continue;
        std::wstring stem = entry.path().stem().wstring();
        std::wstring low = ToLowerW(stem);
        if (low.find(L"uninstall") != std::wstring::npos || low.find(L"readme") != std::wstring::npos ||
            low.find(L"help") != std::wstring::npos || low.find(L"release notes") != std::wstring::npos) continue;
        std::wstring nrm = SquashAlnumW(stem);
        if (nrm.size() < 2) continue;
        out.push_back({stem, nrm, entry.path().wstring(), L"", stem});
    }
}

const std::vector<DiscoveredApp>& GetInstalledAppsCatalog(bool forceRefresh = false) {
    static std::mutex catMu;
    static std::vector<DiscoveredApp> catalog;
    static ULONGLONG lastBuildMs = 0;

    std::lock_guard<std::mutex> lk(catMu);
    ULONGLONG now = GetTickCount64();
    if (!forceRefresh && !catalog.empty() && (now - lastBuildMs) < 120000ULL) return catalog;

    catalog.clear();
    struct BuiltinEntry { const wchar_t* label; const wchar_t* norm; const wchar_t* cmd; const wchar_t* hint; };
    static const BuiltinEntry kBuiltins[] = {
        {L"Spotify", L"spotify", L"spotify:", L"spotify"},
        {L"Brave", L"brave", L"brave.exe", L"brave"},
        {L"Chrome", L"chrome", L"chrome.exe", L"chrome"},
        {L"Edge", L"edge", L"msedge.exe", L"msedge"},
        {L"Firefox", L"firefox", L"firefox.exe", L"firefox"},
        {L"Discord", L"discord", L"discord:", L"discord"},
        {L"WhatsApp", L"whatsapp", L"whatsapp:", L"whatsapp"},
        {L"VS Code", L"vscode", L"code", L"code"},
        {L"Visual Studio Code", L"visualstudiocode", L"code", L"code"},
        {L"Antigravity", L"antigravity", L"antigravity.exe", L"antigravity"},
        {L"File Explorer", L"fileexplorer", L"explorer.exe", L"explorer"},
        {L"File Explorer", L"files", L"explorer.exe", L"explorer"},
        {L"Task Manager", L"taskmanager", L"taskmgr.exe", L"taskmgr"},
        {L"Terminal", L"terminal", L"wt.exe", L"windowsterminal"},
        {L"Windows Terminal", L"windowsterminal", L"wt.exe", L"windowsterminal"},
        {L"Command Prompt", L"cmd", L"cmd.exe", L"cmd"},
        {L"PowerShell", L"powershell", L"powershell.exe", L"powershell"},
        {L"Notepad", L"notepad", L"notepad.exe", L"notepad"},
        {L"Calculator", L"calculator", L"calc.exe", L"calculator"},
        {L"Paint", L"paint", L"mspaint.exe", L"mspaint"},
        {L"Control Panel", L"controlpanel", L"control.exe", L"control"},
        {L"Device Manager", L"devicemanager", L"devmgmt.msc", L"mmc"},
        {L"Disk Management", L"diskmanagement", L"diskmgmt.msc", L"mmc"},
        {L"Services", L"services", L"services.msc", L"mmc"},
        {L"Resource Monitor", L"resourcemonitor", L"resmon.exe", L"perfmon"},
        {L"System Information", L"systeminformation", L"msinfo32.exe", L"msinfo32"},
        {L"Registry Editor", L"registryeditor", L"regedit.exe", L"regedit"},
        {L"Snipping Tool", L"snippingtool", L"ms-screenclip:", L"snippingtool"},
        {L"Word", L"word", L"winword.exe", L"winword"},
        {L"Excel", L"excel", L"excel.exe", L"excel"},
        {L"PowerPoint", L"powerpoint", L"powerpnt.exe", L"powerpnt"},
        {L"VLC", L"vlc", L"vlc.exe", L"vlc"},
        {L"Settings", L"settings", L"ms-settings:", L"settings"},
        {L"Microsoft Store", L"microsoftstore", L"ms-windows-store:", L"winstore"},
        {L"Camera", L"camera", L"microsoft.windows.camera:", L"camera"},
        {L"Clock", L"clock", L"ms-clock:", L"clock"},
        {L"Photos", L"photos", L"ms-photos:", L"photos"},
        {L"Recycle Bin", L"recyclebin", L"shell:RecycleBinFolder", L"explorer"},
        {L"This PC", L"thispc", L"shell:MyComputerFolder", L"explorer"},
    };
    for (const auto& b : kBuiltins) {
        catalog.push_back({b.label, b.norm, b.cmd, L"", b.hint});
    }

    for (HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY hAp = nullptr;
        if (RegOpenKeyExW(hive, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths", 0, KEY_READ, &hAp) == ERROR_SUCCESS && hAp) {
            wchar_t sub[256]{};
            for (DWORD idx = 0; ; ++idx) {
                DWORD subLen = 255;
                if (RegEnumKeyExW(hAp, idx, sub, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                std::wstring stem = fs::path(sub).stem().wstring();
                std::wstring nrm = SquashAlnumW(stem);
                if (nrm.size() >= 2) catalog.push_back({stem, nrm, std::wstring(sub), L"", stem});
            }
            RegCloseKey(hAp);
        }
    }

    for (REFKNOWNFOLDERID fid : {FOLDERID_CommonPrograms, FOLDERID_Programs}) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
            ScanStartMenuDir(fs::path(p), 0, catalog);
            CoTaskMemFree(p);
        }
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellItem* appsRoot = nullptr;
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&appsRoot))) && appsRoot) {
        IEnumShellItems* pEnum = nullptr;
        if (SUCCEEDED(appsRoot->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&pEnum))) && pEnum) {
            IShellItem* item = nullptr;
            while (pEnum->Next(1, &item, nullptr) == S_OK && item) {
                PWSTR disp = nullptr, parsing = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &disp)) && disp &&
                    SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &parsing)) && parsing) {
                    std::wstring label(disp);
                    std::wstring aumid(parsing);
                    std::wstring nrm = SquashAlnumW(label);
                    if (nrm.size() >= 2 && aumid.find(L"Fluidic") == std::wstring::npos) {
                        catalog.push_back({label, nrm, L"explorer.exe", L"shell:AppsFolder\\" + aumid, label});
                    }
                }
                if (disp) CoTaskMemFree(disp);
                if (parsing) CoTaskMemFree(parsing);
                item->Release();
            }
            pEnum->Release();
        }
        appsRoot->Release();
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();

    lastBuildMs = now;
    return catalog;
}

bool CloseOrControlRunningApp(const std::wstring& rawQuery, const wchar_t* verbMode, std::wstring& outMsg) {
    std::wstring q = TrimW(rawQuery);
    for (const wchar_t* strip : {L"the ", L"this ", L"my ", L"app ", L"window "}) {
        if (ToLowerW(q).rfind(strip, 0) == 0) q = TrimW(q.substr(wcslen(strip)));
    }
    for (const wchar_t* tail : {L" app", L" window", L" program", L" application"}) {
        size_t tl = wcslen(tail);
        if (q.size() > tl && ToLowerW(q).compare(q.size() - tl, tl, tail) == 0) q = TrimW(q.substr(0, q.size() - tl));
    }
    std::wstring sq = SquashAlnumW(q);
    if (sq.empty()) return false;

    std::wstring extraAlias = sq;
    if (sq == L"vscode" || sq == L"visualstudiocode") extraAlias = L"code";
    else if (sq == L"edge" || sq == L"microsoftedge") extraAlias = L"msedge";
    else if (sq == L"word" || sq == L"microsoftword") extraAlias = L"winword";
    else if (sq == L"powerpoint") extraAlias = L"powerpnt";
    else if (sq == L"taskmanager") extraAlias = L"taskmgr";
    else if (sq == L"terminal" || sq == L"windowsterminal") extraAlias = L"windowsterminal";
    else if (sq == L"fileexplorer" || sq == L"files") extraAlias = L"explorer";

    struct WinHit { HWND hwnd; DWORD pid; std::wstring proc; std::wstring title; std::wstring cls; };
    std::vector<WinHit> hits;
    struct EnumData { std::wstring sq, alias; std::vector<WinHit>* hits; } ed{sq, extraAlias, &hits};

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || IsFluidicOwnWindow(h)) return TRUE;
        auto* d = reinterpret_cast<EnumData*>(lp);
        wchar_t cls[96]{}, title[512]{};
        GetClassNameW(h, cls, 95);
        GetWindowTextW(h, title, 511);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        std::wstring proc;
        if (pid) {
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hp) {
                wchar_t pb[MAX_PATH]{};
                DWORD pl = MAX_PATH;
                if (QueryFullProcessImageNameW(hp, 0, pb, &pl)) proc = fs::path(pb).stem().wstring();
                CloseHandle(hp);
            }
        }
        std::wstring pSq = SquashAlnumW(proc);
        std::wstring tSq = SquashAlnumW(title);
        if (pSq == L"fluidicisland" || pSq == L"fluidicwall" || pSq == L"whisperserver") return TRUE;

        bool browserMatch = ((d->sq == L"browser") &&
            (pSq == L"brave" || pSq == L"chrome" || pSq == L"msedge" || pSq == L"firefox" || pSq == L"opera" || pSq == L"arc"));
        bool match = browserMatch ||
                     (pSq == d->sq || pSq == d->alias) ||
                     (d->sq.size() >= 3 && (pSq.find(d->sq) != std::wstring::npos || pSq.find(d->alias) != std::wstring::npos || tSq.find(d->sq) != std::wstring::npos));
        if (match) d->hits->push_back({h, pid, proc, title, cls});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ed));

    if (hits.empty() && wcscmp(verbMode, L"kill") == 0) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                int killed = 0;
                do {
                    std::wstring stem = fs::path(pe.szExeFile).stem().wstring();
                    std::wstring pSq = SquashAlnumW(stem);
                    if (pSq == L"explorer" || pSq == L"fluidicisland" || pSq == L"fluidicwall" || pSq == L"whisperserver") continue;
                    if (pSq == sq || pSq == extraAlias || (sq.size() >= 4 && pSq.find(sq) != std::wstring::npos)) {
                        HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                        if (hp) { if (TerminateProcess(hp, 0)) killed++; CloseHandle(hp); }
                    }
                } while (Process32NextW(snap, &pe));
                CloseHandle(snap);
                if (killed > 0) { outMsg = L"Force-closed " + q; return true; }
            } else CloseHandle(snap);
        }
    }

    if (hits.empty()) return false;

    if (wcscmp(verbMode, L"focus") == 0) {
        ForceBringToFront(hits[0].hwnd);
        outMsg = L"Switched to " + (hits[0].title.empty() ? hits[0].proc : hits[0].title);
        return true;
    }
    if (wcscmp(verbMode, L"minimize") == 0) {
        for (const auto& h : hits) ShowWindow(h.hwnd, SW_MINIMIZE);
        outMsg = L"Minimized " + q;
        return true;
    }
    if (wcscmp(verbMode, L"maximize") == 0) {
        ForceBringToFront(hits[0].hwnd);
        ShowWindow(hits[0].hwnd, SW_MAXIMIZE);
        outMsg = L"Maximized " + q;
        return true;
    }
    std::vector<DWORD> pids;
    int closedCount = 0;
    for (const auto& h : hits) {
        if (ToLowerW(h.proc) == L"explorer" && h.cls != L"CabinetWClass") continue;
        PostMessageW(h.hwnd, WM_CLOSE, 0, 0);
        closedCount++;
        if (std::find(pids.begin(), pids.end(), h.pid) == pids.end()) pids.push_back(h.pid);
    }
    if (wcscmp(verbMode, L"kill") == 0) {
        Sleep(120);
        for (DWORD pid : pids) {
            HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (hp) {
                wchar_t pb[MAX_PATH]{}; DWORD pl = MAX_PATH;
                bool isShell = (QueryFullProcessImageNameW(hp, 0, pb, &pl) && ToLowerW(fs::path(pb).stem().wstring()) == L"explorer");
                if (!isShell) TerminateProcess(hp, 0);
                CloseHandle(hp);
            }
        }
    }
    if (closedCount > 0) {
        outMsg = (wcscmp(verbMode, L"kill") == 0 ? L"Force-closed " : L"Closed ") + hits[0].proc;
        return true;
    }
    return false;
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

void PlayOutcomeChimeAsync(bool isError) {
    std::thread([isError]() {
        constexpr DWORD kRate = 22050;
        auto addTone = [](std::vector<int16_t>& pcm, double freqHz, int ms, double amp) {
            int n = (kRate * ms) / 1000;
            int fade = std::min(n / 4, static_cast<int>((kRate * 12) / 1000));
            for (int i = 0; i < n; ++i) {
                double t = static_cast<double>(i) / kRate;
                double env = 1.0;
                if (i < fade) env = static_cast<double>(i) / std::max(1, fade);
                else if (i > n - fade) env = static_cast<double>(n - i) / std::max(1, fade);
                double s = std::sin(2.0 * 3.14159265358979323846 * freqHz * t) * env * amp;
                pcm.push_back(static_cast<int16_t>(std::clamp(s * 32767.0, -32767.0, 32767.0)));
            }
        };
        auto addGap = [](std::vector<int16_t>& pcm, int ms) {
            pcm.insert(pcm.end(), (kRate * ms) / 1000, 0);
        };

        std::vector<int16_t> pcm;
        if (!isError) {
            // Crisp ascending two-note confirmation chime (E5 -> B5)
            addTone(pcm, 659.25, 65, 0.22);
            addGap(pcm, 20);
            addTone(pcm, 987.77, 105, 0.25);
        } else {
            // Soft low descending two-note error chime (Eb4 -> Bb3)
            addTone(pcm, 311.13, 85, 0.26);
            addGap(pcm, 25);
            addTone(pcm, 233.08, 125, 0.28);
        }

        uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
        uint32_t riffSize = 36 + dataBytes;
        std::vector<uint8_t> wav(44 + dataBytes);
        memcpy(wav.data(), "RIFF", 4);
        memcpy(wav.data() + 4, &riffSize, 4);
        memcpy(wav.data() + 8, "WAVEfmt ", 8);
        uint32_t fmtSz = 16; uint16_t pcmFmt = 1, ch = 1, blk = 2, bps = 16;
        uint32_t sr = kRate, byteRate = kRate * 2;
        memcpy(wav.data() + 16, &fmtSz, 4);
        memcpy(wav.data() + 20, &pcmFmt, 2);
        memcpy(wav.data() + 22, &ch, 2);
        memcpy(wav.data() + 24, &sr, 4);
        memcpy(wav.data() + 28, &byteRate, 4);
        memcpy(wav.data() + 32, &blk, 2);
        memcpy(wav.data() + 34, &bps, 2);
        memcpy(wav.data() + 36, "data", 4);
        memcpy(wav.data() + 40, &dataBytes, 4);
        if (dataBytes > 0) memcpy(wav.data() + 44, pcm.data(), dataBytes);
        PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_SYNC | SND_NODEFAULT);
    }).detach();
}

void LaunchUrlInSelectedBrowser(const std::wstring& url, const std::wstring& browserExe, const std::wstring& browserHint) {
    if (!browserExe.empty()) {
        LaunchTargetToFront(browserExe, browserHint.empty() ? L"browser" : browserHint, url);
    } else {
        LaunchTargetToFront(url, L"browser");
    }
}

void ResolveAndOpenYoutubeVideoAsync(std::wstring query, std::wstring browserExe, std::wstring browserHint) {
    std::thread([query = std::move(query), browserExe = std::move(browserExe), browserHint = std::move(browserHint)]() {
        std::wstring encoded = UrlEncodeW(query);
        std::wstring finalUrl = L"https://www.youtube.com/results?search_query=" + encoded;

        HINTERNET hSess = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
        if (hSess) {
            WinHttpSetTimeouts(hSess, 1400, 1600, 1800, 1800);
            HINTERNET hConn = WinHttpConnect(hSess, L"www.youtube.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (hConn) {
                std::wstring path = L"/results?search_query=" + encoded;
                HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                    WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
                if (hReq) {
                    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                        WinHttpReceiveResponse(hReq, nullptr)) {
                        std::string html;
                        DWORD avail = 0;
                        const std::string marker = "\"videoRenderer\":{\"videoId\":\"";
                        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && html.size() < 480 * 1024) {
                            std::string chunk(avail, '\0');
                            DWORD rd = 0;
                            if (!WinHttpReadData(hReq, chunk.data(), avail, &rd) || rd == 0) break;
                            html.append(chunk.data(), rd);
                            size_t mpos = html.find(marker);
                            if (mpos != std::string::npos && html.size() >= mpos + marker.size() + 11) {
                                std::string vid = html.substr(mpos + marker.size(), 11);
                                bool valid = true;
                                for (char c : vid) {
                                    if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') { valid = false; break; }
                                }
                                if (valid) finalUrl = L"https://www.youtube.com/watch?v=" + Utf8ToWide(vid);
                                break;
                            }
                        }
                    }
                    WinHttpCloseHandle(hReq);
                }
                WinHttpCloseHandle(hConn);
            }
            WinHttpCloseHandle(hSess);
        }
        LaunchUrlInSelectedBrowser(finalUrl, browserExe, browserHint);
    }).detach();
}

void PlayInSpotifyAsync(std::wstring query, bool /*autoPlay*/) {
    std::wstring encoded = UrlEncodeW(query);
    LaunchTargetToFront(L"spotify:search:" + encoded, L"spotify");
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
    StopLiveCopilot();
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
    if (notifyHwnd_ && IsWindow(notifyHwnd_) && !shuttingDown_) {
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
                    int prv = std::clamp(_wtoi(wp.substr(0, p1).c_str()), 0, 4);
                    provider_ = static_cast<AiProvider>(prv);
                    modelName_ = wp.substr(p1 + 1, p2 - p1 - 1);
                    if (provider_ == AiProvider::Groq && modelName_ == L"llama-3.1-8b-instant") {
                        modelName_ = L"qwen/qwen3.8-27b";
                    }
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
        if (GetEnvironmentVariableW(L"GROQ_API_KEY", buf, 511) > 0) {
            provider_ = AiProvider::Groq;
            modelName_ = L"qwen/qwen3.8-27b";
            apiKey_ = buf;
        } else if (GetEnvironmentVariableW(L"GEMINI_API_KEY", buf, 511) > 0) {
            provider_ = AiProvider::Gemini;
            modelName_ = L"gemini-2.5-flash-lite";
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
        int next = (static_cast<int>(provider_) + 1) % 5;
        provider_ = static_cast<AiProvider>(next);
        if (provider_ == AiProvider::Gemini) modelName_ = L"gemini-2.5-flash-lite";
        else if (provider_ == AiProvider::OpenAI) modelName_ = L"gpt-4o-mini";
        else if (provider_ == AiProvider::Anthropic) modelName_ = L"claude-sonnet-4-20250514";
        else if (provider_ == AiProvider::Groq) modelName_ = L"qwen/qwen3.8-27b";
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
    if (txt.rfind(L"gsk_", 0) == 0) {
        detected = AiProvider::Groq;
        model = L"qwen/qwen3.8-27b";
    } else if (txt.rfind(L"AIza", 0) == 0) {
        detected = AiProvider::Gemini;
        model = L"gemini-2.5-flash-lite";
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
    s.copilot = copilot_;
    return s;
}

// --- Zero-Key Local Reflexes (< 5ms, handles PC apps, settings, browser tabs, windows & web) ---
bool AssistantEngine::TryLocalReflex(const std::wstring& input, std::wstring& outOutcome) {
    std::wstring lc = ToLowerW(TrimW(input));
    while (!lc.empty() && (lc.back() == L'.' || lc.back() == L'!' || lc.back() == L'?' || lc.back() == L',')) {
        lc.pop_back();
    }
    lc = TrimW(lc);
    for (const wchar_t* prefix : {L"hey ", L"ok ", L"okay ", L"please ", L"can you ", L"could you ", L"would you ", L"kindly ", L"just "}) {
        size_t plen = wcslen(prefix);
        if (lc.rfind(prefix, 0) == 0) lc = TrimW(lc.substr(plen));
    }
    for (const wchar_t* suffix : {L" please", L" right now", L" now", L" for me"}) {
        size_t slen = wcslen(suffix);
        if (lc.size() > slen && lc.compare(lc.size() - slen, slen, suffix) == 0) {
            lc = TrimW(lc.substr(0, lc.size() - slen));
        }
    }
    if (lc.empty()) return false;

    // Extract explicit target browser ("in brave open ...", "... in chrome", "open brave and ...")
    std::wstring targetBrowserExe, targetBrowserHint;
    struct BrowserTag { const wchar_t* kw; const wchar_t* exe; const wchar_t* hint; };
    static const BrowserTag kBrowsers[] = {
        {L"brave",   L"brave.exe",   L"brave"},
        {L"chrome",  L"chrome.exe",  L"chrome"},
        {L"edge",    L"msedge.exe",  L"msedge"},
        {L"firefox", L"firefox.exe", L"firefox"},
    };
    for (const auto& br : kBrowsers) {
        for (const wchar_t* prep : {L"in ", L"on ", L"using ", L"with ", L"via "}) {
            std::wstring pat = std::wstring(prep) + br.kw;
            size_t p = lc.find(pat);
            if (p != std::wstring::npos) {
                size_t endP = p + pat.size();
                if (endP == lc.size() || lc[endP] == L' ') {
                    targetBrowserExe = br.exe;
                    targetBrowserHint = br.hint;
                    lc = TrimW(lc.substr(0, p) + L" " + lc.substr(endP));
                    break;
                }
            }
        }
        if (!targetBrowserExe.empty()) break;
    }
    for (const auto& br : kBrowsers) {
        std::wstring lead = std::wstring(L"open ") + br.kw + L" and ";
        if (lc.rfind(lead, 0) == 0) {
            targetBrowserExe = br.exe;
            targetBrowserHint = br.hint;
            lc = TrimW(lc.substr(lead.size()));
            break;
        }
    }

    auto contains = [&](const wchar_t* kw) { return lc.find(kw) != std::wstring::npos; };
    auto containsAny = [&](std::initializer_list<const wchar_t*> kws) {
        for (const wchar_t* k : kws) if (lc.find(k) != std::wstring::npos) return true;
        return false;
    };

    auto sendToTargetWindow = [&](const std::wstring& hint, WORD mod1, WORD vk, WORD mod2 = 0) {
        HWND target = FindTopmostExternalWindow(hint);
        if (target) {
            ForceBringToFront(target);
            Sleep(55);
        }
        SendKeyChord(mod1, vk, mod2);
    };

    // 1. Built-in Folders
    if (containsAny({L"screenshots folder", L"screenshot folder", L"my screenshots"})) { OpenKnownFolder(FOLDERID_Screenshots); outOutcome = L"Opened Screenshots"; return true; }
    if (containsAny({L"downloads", L"download folder"}) || lc == L"download") { OpenKnownFolder(FOLDERID_Downloads); outOutcome = L"Opened Downloads"; return true; }
    if (containsAny({L"documents", L"document folder"}) || lc == L"document") { OpenKnownFolder(FOLDERID_Documents); outOutcome = L"Opened Documents"; return true; }
    if (containsAny({L"desktop folder"}) || lc == L"open desktop") { OpenKnownFolder(FOLDERID_Desktop); outOutcome = L"Opened Desktop"; return true; }
    if (containsAny({L"pictures folder", L"my pictures"}) || lc == L"pictures") { OpenKnownFolder(FOLDERID_Pictures); outOutcome = L"Opened Pictures"; return true; }
    if (containsAny({L"music folder", L"my music"})) { OpenKnownFolder(FOLDERID_Music); outOutcome = L"Opened Music folder"; return true; }
    if (containsAny({L"video folder", L"videos folder", L"my videos"})) { OpenKnownFolder(FOLDERID_Videos); outOutcome = L"Opened Videos folder"; return true; }
    if (containsAny({L"user folder", L"home folder"})) { OpenKnownFolder(FOLDERID_Profile); outOutcome = L"Opened User folder"; return true; }
    if (contains(L"appdata")) { OpenKnownFolder(FOLDERID_LocalAppData); outOutcome = L"Opened AppData"; return true; }
    if (contains(L"recycle bin")) { LaunchTargetToFront(L"shell:RecycleBinFolder", L"explorer"); outOutcome = L"Opened Recycle Bin"; return true; }
    if (containsAny({L"this pc", L"my computer"})) { LaunchTargetToFront(L"shell:MyComputerFolder", L"explorer"); outOutcome = L"Opened This PC"; return true; }

    // 2. Windows Settings Subpages (ms-settings:*) — zero API key
    struct SettingsMap { std::initializer_list<const wchar_t*> kws; const wchar_t* uri; const wchar_t* label; };
    static const SettingsMap kSettings[] = {
        {{L"installed app", L"apps and feature", L"apps & feature", L"uninstall", L"app feature", L"manage app"}, L"ms-settings:appsfeatures", L"Opened Installed Apps Settings"},
        {{L"startup app", L"startup program"}, L"ms-settings:startupapps", L"Opened Startup Apps"},
        {{L"default app", L"default browser"}, L"ms-settings:defaultapps", L"Opened Default Apps"},
        {{L"bluetooth"}, L"ms-settings:bluetooth", L"Opened Bluetooth Settings"},
        {{L"wi-fi", L"wifi", L"wireless"}, L"ms-settings:network-wifi", L"Opened Wi-Fi Settings"},
        {{L"hotspot"}, L"ms-settings:network-mobilehotspot", L"Opened Mobile Hotspot Settings"},
        {{L"vpn"}, L"ms-settings:network-vpn", L"Opened VPN Settings"},
        {{L"network", L"ethernet", L"internet setting"}, L"ms-settings:network", L"Opened Network Settings"},
        {{L"night light", L"blue light"}, L"ms-settings:nightlight", L"Opened Night Light Settings"},
        {{L"display setting", L"screen resolution", L"refresh rate", L"monitor setting"}, L"ms-settings:display", L"Opened Display Settings"},
        {{L"volume mixer"}, L"ms-settings:apps-volume", L"Opened Volume Mixer"},
        {{L"sound setting", L"audio setting", L"speaker setting", L"microphone setting"}, L"ms-settings:sound", L"Opened Sound Settings"},
        {{L"battery", L"power setting", L"sleep setting"}, L"ms-settings:powersleep", L"Opened Power & Battery Settings"},
        {{L"storage setting", L"storage sense", L"disk space"}, L"ms-settings:storagesense", L"Opened Storage Settings"},
        {{L"windows update", L"check for update", L"update setting"}, L"ms-settings:windowsupdate", L"Opened Windows Update"},
        {{L"wallpaper", L"background setting"}, L"ms-settings:personalization-background", L"Opened Background Settings"},
        {{L"accent color", L"color setting", L"dark mode", L"light mode"}, L"ms-settings:colors", L"Opened Color & Theme Mode Settings"},
        {{L"theme setting", L"themes"}, L"ms-settings:themes", L"Opened Themes Settings"},
        {{L"taskbar setting"}, L"ms-settings:taskbar", L"Opened Taskbar Settings"},
        {{L"personalization"}, L"ms-settings:personalization", L"Opened Personalization"},
        {{L"lock screen setting"}, L"ms-settings:lockscreen", L"Opened Lock Screen Settings"},
        {{L"notification setting"}, L"ms-settings:notifications", L"Opened Notification Settings"},
        {{L"windows defender", L"windows security", L"antivirus", L"virus"}, L"ms-settings:windowsdefender", L"Opened Windows Security"},
        {{L"camera privacy"}, L"ms-settings:privacy-webcam", L"Opened Camera Privacy"},
        {{L"microphone privacy", L"mic privacy"}, L"ms-settings:privacy-microphone", L"Opened Mic Privacy"},
        {{L"privacy"}, L"ms-settings:privacy", L"Opened Privacy Settings"},
        {{L"date and time", L"time setting"}, L"ms-settings:dateandtime", L"Opened Date & Time Settings"},
        {{L"language", L"keyboard layout"}, L"ms-settings:regionlanguage", L"Opened Language Settings"},
        {{L"touchpad"}, L"ms-settings:devices-touchpad", L"Opened Touchpad Settings"},
        {{L"mouse setting"}, L"ms-settings:mousetouchpad", L"Opened Mouse & Touchpad"},
        {{L"about pc", L"about system", L"pc spec", L"system setting", L"about windows"}, L"ms-settings:about", L"Opened System About"},
        {{L"accessibility", L"ease of access"}, L"ms-settings:easeofaccess", L"Opened Accessibility"},
        {{L"game mode", L"gaming setting"}, L"ms-settings:gaming-gamemode", L"Opened Game Mode"},
        {{L"clipboard setting"}, L"ms-settings:clipboard", L"Opened Clipboard Settings"},
        {{L"account setting", L"sign-in option"}, L"ms-settings:yourinfo", L"Opened Account Settings"},
        {{L"windows setting", L"pc setting", L"open setting", L"open settings"}, L"ms-settings:", L"Opened Windows Settings"},
    };
    if (!contains(L"close ") && !contains(L"quit ")) {
        for (const auto& s : kSettings) {
            if (containsAny(s.kws)) {
                LaunchTargetToFront(s.uri, L"settings");
                outOutcome = s.label;
                return true;
            }
        }
    }

    // 3. System / Admin Utilities
    struct ToolMap { std::initializer_list<const wchar_t*> kws; const wchar_t* cmd; const wchar_t* hint; const wchar_t* label; };
    static const ToolMap kSysTools[] = {
        {{L"task manager"}, L"taskmgr.exe", L"taskmgr", L"Opened Task Manager"},
        {{L"control panel"}, L"control.exe", L"control", L"Opened Control Panel"},
        {{L"device manager"}, L"devmgmt.msc", L"mmc", L"Opened Device Manager"},
        {{L"disk management"}, L"diskmgmt.msc", L"mmc", L"Opened Disk Management"},
        {{L"windows services", L"open services", L"services console"}, L"services.msc", L"mmc", L"Opened Services"},
        {{L"resource monitor"}, L"resmon.exe", L"perfmon", L"Opened Resource Monitor"},
        {{L"system info", L"system information"}, L"msinfo32.exe", L"msinfo32", L"Opened System Information"},
        {{L"event viewer"}, L"eventvwr.msc", L"mmc", L"Opened Event Viewer"},
        {{L"registry editor", L"regedit"}, L"regedit.exe", L"regedit", L"Opened Registry Editor"},
        {{L"screenshot", L"snip"}, L"ms-screenclip:", L"snippingtool", L"Opened Snipping Overlay"},
        {{L"camera"}, L"microsoft.windows.camera:", L"camera", L"Opened Camera"},
        {{L"microsoft store", L"windows store"}, L"ms-windows-store:", L"winstore", L"Opened Microsoft Store"},
        {{L"calculator"}, L"calc.exe", L"calculator", L"Opened Calculator"},
    };
    if (!contains(L"close ") && !contains(L"quit ") && !contains(L"kill ")) {
        for (const auto& t : kSysTools) {
            if (containsAny(t.kws) || lc == L"services" || lc == L"calc") {
                if (lc == L"services") { LaunchTargetToFront(L"services.msc", L"mmc"); outOutcome = L"Opened Services"; return true; }
                if (lc == L"calc") { LaunchTargetToFront(L"calc.exe", L"calculator"); outOutcome = L"Opened Calculator"; return true; }
                LaunchTargetToFront(t.cmd, t.hint);
                outOutcome = t.label;
                return true;
            }
        }
    }

    // 4. Browser Tab & Navigation Reflexes (automatically focuses the browser window first!)
    if (contains(L"tab") && containsAny({L"reopen", L"undo", L"restore"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'T', VK_SHIFT);
        outOutcome = L"Reopened closed tab";
        return true;
    }
    if (contains(L"tab") && contains(L"all") && containsAny({L"close", L"shut"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'W', VK_SHIFT);
        outOutcome = L"Closed browser window tabs";
        return true;
    }
    if (contains(L"tab") && containsAny({L"close", L"shut", L"kill"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'W');
        outOutcome = L"Closed browser tab";
        return true;
    }
    if (contains(L"tab") && containsAny({L"new", L"open", L"another"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'T');
        outOutcome = L"Opened new browser tab";
        return true;
    }
    if (contains(L"tab") && containsAny({L"next", L"right", L"switch"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, VK_TAB);
        outOutcome = L"Switched to next tab";
        return true;
    }
    if (contains(L"tab") && containsAny({L"previous", L"prev", L"left"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, VK_TAB, VK_SHIFT);
        outOutcome = L"Switched to previous tab";
        return true;
    }
    if (containsAny({L"refresh page", L"reload page", L"refresh tab", L"reload tab"}) || lc == L"refresh" || lc == L"reload") {
        sendToTargetWindow(L"browser", 0, VK_F5);
        outOutcome = L"Reloaded page";
        return true;
    }
    if (containsAny({L"go back", L"previous page", L"back page"})) {
        sendToTargetWindow(L"browser", VK_MENU, VK_LEFT);
        outOutcome = L"Went back";
        return true;
    }
    if (containsAny({L"go forward", L"next page", L"forward page"})) {
        sendToTargetWindow(L"browser", VK_MENU, VK_RIGHT);
        outOutcome = L"Went forward";
        return true;
    }
    if (containsAny({L"incognito", L"private window", L"private browsing"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'N', VK_SHIFT);
        outOutcome = L"Opened private window";
        return true;
    }
    if (containsAny({L"browser history", L"open history", L"show history"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'H');
        outOutcome = L"Opened browser history";
        return true;
    }
    if (containsAny({L"bookmark this", L"bookmark page", L"bookmark tab"})) {
        sendToTargetWindow(L"browser", VK_CONTROL, 'D');
        outOutcome = L"Bookmarked page";
        return true;
    }
    if (contains(L"zoom in")) { sendToTargetWindow(L"", VK_CONTROL, VK_OEM_PLUS); outOutcome = L"Zoomed in"; return true; }
    if (contains(L"zoom out")) { sendToTargetWindow(L"", VK_CONTROL, VK_OEM_MINUS); outOutcome = L"Zoomed out"; return true; }
    if (contains(L"reset zoom")) { sendToTargetWindow(L"", VK_CONTROL, '0'); outOutcome = L"Reset zoom"; return true; }
    if (containsAny({L"full screen", L"fullscreen"})) { sendToTargetWindow(L"", 0, VK_F11); outOutcome = L"Toggled fullscreen"; return true; }

    // 5. Window Management, Desktops, System Shortcuts & Audio/Brightness
    if (containsAny({L"lock pc", L"lock screen", L"lock my pc", L"lock computer"})) {
        LockWorkStation();
        outOutcome = L"Locked PC";
        return true;
    }
    if (containsAny({L"quieter", L"volume down", L"lower volume", L"decrease volume"})) {
        if (cb_.adjustVolume) cb_.adjustVolume(-0.12f);
        outOutcome = L"Volume -12%";
        return true;
    }
    if (containsAny({L"louder", L"volume up", L"increase volume", L"turn up"})) {
        if (cb_.adjustVolume) cb_.adjustVolume(0.12f);
        outOutcome = L"Volume +12%";
        return true;
    }
    if (contains(L"unmute")) {
        if (cb_.setMute) cb_.setMute(false);
        outOutcome = L"Unmuted audio";
        return true;
    }
    if (containsAny({L"mute mic", L"unmute mic", L"mute microphone"})) {
        if (cb_.toggleMicMute) cb_.toggleMicMute();
        outOutcome = L"Toggled microphone";
        return true;
    }
    if (contains(L"mute")) {
        if (cb_.setMute) cb_.setMute(true);
        outOutcome = L"Muted audio";
        return true;
    }
    if (lc == L"play" || lc == L"pause" || lc == L"resume" ||
        containsAny({L"play pause", L"resume music", L"pause music", L"pause song", L"play music", L"stop music",
                     L"play this song", L"play the song", L"play current song", L"pause the song", L"pause this song", L"stop the song"})) {
        if (cb_.mediaPlayPause) cb_.mediaPlayPause();
        outOutcome = L"Toggled playback";
        return true;
    }
    if (lc == L"skip" || lc == L"next" || lc == L"skip this" ||
        containsAny({L"next song", L"next track", L"skip song", L"skip track", L"play next"})) {
        if (cb_.mediaNext) cb_.mediaNext();
        outOutcome = L"Next track";
        return true;
    }
    if (lc == L"previous" || (contains(L"prev") && containsAny({L"song", L"track"}))) {
        if (cb_.mediaPrev) cb_.mediaPrev();
        outOutcome = L"Previous track";
        return true;
    }
    if (containsAny({L"brightness up", L"brighter", L"increase brightness"})) {
        if (cb_.adjustBrightness) cb_.adjustBrightness(12);
        outOutcome = L"Brightness +12%";
        return true;
    }
    if (containsAny({L"brightness down", L"dimmer", L"decrease brightness", L"lower brightness"})) {
        if (cb_.adjustBrightness) cb_.adjustBrightness(-12);
        outOutcome = L"Brightness -12%";
        return true;
    }
    if (contains(L"snap left"))  { sendToTargetWindow(L"", VK_LWIN, VK_LEFT);  outOutcome = L"Snapped window left";  return true; }
    if (contains(L"snap right")) { sendToTargetWindow(L"", VK_LWIN, VK_RIGHT); outOutcome = L"Snapped window right"; return true; }
    if (containsAny({L"show desktop", L"minimize all"})) { SendKeyChord(VK_LWIN, 'D'); outOutcome = L"Toggled Desktop"; return true; }
    if (containsAny({L"task view", L"show all windows"})) { SendKeyChord(VK_LWIN, VK_TAB); outOutcome = L"Opened Task View"; return true; }
    if (containsAny({L"switch window", L"alt tab"})) { SendKeyChord(VK_MENU, VK_TAB); outOutcome = L"Switched window"; return true; }
    if (containsAny({L"quick settings", L"control center", L"action center"})) { SendKeyChord(VK_LWIN, 'A'); outOutcome = L"Opened Quick Settings"; return true; }
    if (containsAny({L"notification center", L"open notifications"})) { SendKeyChord(VK_LWIN, 'N'); outOutcome = L"Opened Notifications"; return true; }
    if (containsAny({L"clipboard history", L"open clipboard"})) { SendKeyChord(VK_LWIN, 'V'); outOutcome = L"Opened Clipboard"; return true; }
    if (containsAny({L"emoji", L"open emoji"})) { SendKeyChord(VK_LWIN, VK_OEM_PERIOD); outOutcome = L"Opened Emoji Picker"; return true; }
    if (contains(L"new desktop")) { SendKeyChord(VK_LWIN, 'D', VK_CONTROL); outOutcome = L"Created virtual desktop"; return true; }
    if (contains(L"next desktop")) { SendKeyChord(VK_LWIN, VK_RIGHT, VK_CONTROL); outOutcome = L"Next virtual desktop"; return true; }
    if (containsAny({L"previous desktop", L"prev desktop"})) { SendKeyChord(VK_LWIN, VK_LEFT, VK_CONTROL); outOutcome = L"Previous virtual desktop"; return true; }
    if (contains(L"close desktop")) { SendKeyChord(VK_LWIN, VK_F4, VK_CONTROL); outOutcome = L"Closed virtual desktop"; return true; }
    if (containsAny({L"close this window", L"close the window", L"close window", L"close current window", L"close this app", L"close active app"})) {
        HWND target = FindTopmostExternalWindow();
        if (target) {
            PostMessageW(target, WM_CLOSE, 0, 0);
            outOutcome = L"Closed active window";
        } else {
            outOutcome = L"No active window to close";
        }
        return true;
    }

    // 6. Close / Quit / Force Kill any specific running app
    static const wchar_t* kKillVerbs[]  = {L"force close ", L"force quit ", L"kill ", L"end task "};
    static const wchar_t* kCloseVerbs[] = {L"close ", L"quit ", L"exit ", L"shut down "};
    for (const wchar_t* kv : kKillVerbs) {
        if (lc.rfind(kv, 0) == 0) {
            std::wstring q = TrimW(lc.substr(wcslen(kv)));
            if (CloseOrControlRunningApp(q, L"kill", outOutcome)) return true;
            outOutcome = L"Couldn't find running app: " + q;
            return true;
        }
    }
    for (const wchar_t* cv : kCloseVerbs) {
        if (lc.rfind(cv, 0) == 0) {
            std::wstring q = TrimW(lc.substr(wcslen(cv)));
            if (q == L"pc" || q == L"computer" || q == L"laptop") break;
            if (CloseOrControlRunningApp(q, L"close", outOutcome)) return true;
            outOutcome = q + L" isn't currently open";
            return true;
        }
    }

    if (lc.rfind(L"minimize ", 0) == 0) {
        std::wstring q = TrimW(lc.substr(9));
        if (CloseOrControlRunningApp(q, L"minimize", outOutcome)) return true;
    }
    if (lc == L"minimize") { sendToTargetWindow(L"", VK_LWIN, VK_DOWN); outOutcome = L"Minimized window"; return true; }
    if (lc.rfind(L"maximize ", 0) == 0) {
        std::wstring q = TrimW(lc.substr(9));
        if (CloseOrControlRunningApp(q, L"maximize", outOutcome)) return true;
    }
    if (lc == L"maximize") { sendToTargetWindow(L"", VK_LWIN, VK_UP); outOutcome = L"Maximized window"; return true; }

    // 7a. Spotify Direct Search & Play ("search for funk song and play in spotify", "play X in spotify", etc.)
    if (contains(L"spotify") && (contains(L"search") || contains(L"play") || contains(L"find") || contains(L"and "))) {
        std::wstring spQ = lc;
        bool wantPlay = contains(L"play");
        for (const wchar_t* strip : {L" in spotify", L" on spotify", L" using spotify", L" with spotify", L"open spotify and ", L"in spotify ", L"on spotify ", L"spotify "}) {
            size_t pos = spQ.find(strip);
            while (pos != std::wstring::npos) {
                spQ = TrimW(spQ.substr(0, pos) + L" " + spQ.substr(pos + wcslen(strip)));
                pos = spQ.find(strip);
            }
        }
        for (const wchar_t* verb : {L"search for ", L"search ", L"find ", L"play "}) {
            if (spQ.rfind(verb, 0) == 0) spQ = TrimW(spQ.substr(wcslen(verb)));
        }
        for (const wchar_t* tail : {L" and play it", L" and play", L" then play it", L" then play"}) {
            size_t pos = spQ.find(tail);
            if (pos != std::wstring::npos) spQ = TrimW(spQ.substr(0, pos) + L" " + spQ.substr(pos + wcslen(tail)));
        }
        if (!spQ.empty() && spQ != L"music" && spQ != L"song" && spQ != L"the song") {
            PlayInSpotifyAsync(spQ, wantPlay);
            outOutcome = (wantPlay ? L"Playing in Spotify: " : L"Searching Spotify: ") + spQ;
            return true;
        }
    }

    // 7. YouTube Video/Episode Direct Play + Websites & Web Search (supports target browser!)
    if (contains(L"youtube")) {
        std::wstring ytQuery;
        bool autoPlay = false;

        // Pattern A: "open youtube and [in that / then] open/play/watch/search <query>"
        size_t ytPos = lc.find(L"youtube");
        size_t andPos = lc.find(L" and ", ytPos);
        if (andPos != std::wstring::npos) {
            std::wstring rest = TrimW(lc.substr(andPos + 5));
            for (const wchar_t* lead : {L"in that ", L"on that ", L"in it ", L"there ", L"then ", L"open ", L"play ", L"watch ", L"find ", L"search for ", L"search "}) {
                size_t l = wcslen(lead);
                if (rest.rfind(lead, 0) == 0) {
                    if (wcscmp(lead, L"open ") == 0 || wcscmp(lead, L"play ") == 0 || wcscmp(lead, L"watch ") == 0) autoPlay = true;
                    rest = TrimW(rest.substr(l));
                }
            }
            if (rest.find(L"search ") == std::wstring::npos) autoPlay = true;
            ytQuery = rest;
        }

        // Pattern B: "play/open/watch <query> on/in youtube"
        if (ytQuery.empty()) {
            for (const wchar_t* onYt : {L" on youtube", L" in youtube"}) {
                size_t p = lc.find(onYt);
                if (p != std::wstring::npos && p > 2) {
                    std::wstring left = TrimW(lc.substr(0, p));
                    for (const wchar_t* lead : {L"open ", L"play ", L"watch ", L"find ", L"search for ", L"search "}) {
                        size_t l = wcslen(lead);
                        if (left.rfind(lead, 0) == 0) left = TrimW(left.substr(l));
                    }
                    ytQuery = left;
                    autoPlay = true;
                    break;
                }
            }
        }

        // Pattern C: "search youtube for <query>" / "youtube search <query>" / "youtube <query>"
        if (ytQuery.empty()) {
            if (lc.rfind(L"search youtube for ", 0) == 0) ytQuery = TrimW(lc.substr(19));
            else if (lc.rfind(L"search youtube ", 0) == 0) ytQuery = TrimW(lc.substr(15));
            else if (lc.rfind(L"youtube search ", 0) == 0) ytQuery = TrimW(lc.substr(15));
            else if (lc.rfind(L"youtube ", 0) == 0) { ytQuery = TrimW(lc.substr(8)); autoPlay = true; }
        }

        if (!ytQuery.empty()) {
            if (autoPlay) {
                ResolveAndOpenYoutubeVideoAsync(ytQuery, targetBrowserExe, targetBrowserHint);
                outOutcome = L"Opening YouTube: " + ytQuery;
            } else {
                LaunchUrlInSelectedBrowser(L"https://www.youtube.com/results?search_query=" + UrlEncodeW(ytQuery), targetBrowserExe, targetBrowserHint);
                outOutcome = L"Searched YouTube: " + ytQuery;
            }
            return true;
        }
    }
    if (lc.rfind(L"search ", 0) == 0 || lc.rfind(L"google ", 0) == 0) {
        size_t sp = lc.find(L' ');
        std::wstring q = (sp != std::wstring::npos) ? TrimW(lc.substr(sp + 1)) : L"";
        if (q.rfind(L"for ", 0) == 0) q = TrimW(q.substr(4));
        if (!q.empty()) {
            LaunchUrlInSelectedBrowser(L"https://www.google.com/search?q=" + UrlEncodeW(q), targetBrowserExe, targetBrowserHint);
            outOutcome = L"Searched Google: " + q;
            return true;
        }
    }

    struct SiteMap { const wchar_t* kw; const wchar_t* url; const wchar_t* label; };
    static const SiteMap kSites[] = {
        {L"youtube",         L"https://www.youtube.com",         L"YouTube"},
        {L"gmail",           L"https://mail.google.com",         L"Gmail"},
        {L"google docs",     L"https://docs.google.com",         L"Google Docs"},
        {L"google drive",    L"https://drive.google.com",        L"Google Drive"},
        {L"google sheets",   L"https://sheets.google.com",       L"Google Sheets"},
        {L"google calendar", L"https://calendar.google.com",     L"Google Calendar"},
        {L"google maps",     L"https://maps.google.com",         L"Google Maps"},
        {L"github",          L"https://github.com",              L"GitHub"},
        {L"chatgpt",         L"https://chatgpt.com",             L"ChatGPT"},
        {L"claude",          L"https://claude.ai",               L"Claude"},
        {L"gemini",          L"https://gemini.google.com",       L"Gemini"},
        {L"perplexity",      L"https://www.perplexity.ai",       L"Perplexity"},
        {L"reddit",          L"https://www.reddit.com",          L"Reddit"},
        {L"instagram",       L"https://www.instagram.com",       L"Instagram"},
        {L"twitter",         L"https://x.com",                   L"X / Twitter"},
        {L"linkedin",        L"https://www.linkedin.com",        L"LinkedIn"},
        {L"netflix",         L"https://www.netflix.com",         L"Netflix"},
        {L"prime video",     L"https://www.primevideo.com",      L"Prime Video"},
        {L"whatsapp web",    L"https://web.whatsapp.com",        L"WhatsApp Web"},
        {L"spotify web",     L"https://open.spotify.com",        L"Spotify Web"},
        {L"wikipedia",       L"https://www.wikipedia.org",       L"Wikipedia"},
        {L"amazon",          L"https://www.amazon.in",           L"Amazon"},
    };

    // 8. Timers, Vault Diary, Screen Coaches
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
    if (containsAny({L"where did i leave off", L"last time", L"diary"})) {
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
    if (containsAny({L"check my work", L"red pen"})) {
        TriggerRedPenCheck();
        outOutcome = L"Checking screen work with Red Pen...";
        return true;
    }
    if (containsAny({L"coach me on speaking", L"speaking practice"})) {
        StartCoach(0, 3);
        outOutcome = L"Started 3m Speaking Practice";
        return true;
    }

    // 9. Open / Launch / Switch to ANY installed app, running window, or website on this PC!
    static const wchar_t* kOpenVerbs[] = {L"open up ", L"pull up ", L"bring up ", L"switch to ", L"go to ", L"focus ", L"show ", L"launch ", L"start ", L"open "};
    std::wstring target;
    bool preferSwitchOnly = false;
    for (const wchar_t* v : kOpenVerbs) {
        size_t pos = lc.find(v);
        if (pos != std::wstring::npos && pos < 20) {
            target = TrimW(lc.substr(pos + wcslen(v)));
            preferSwitchOnly = (wcscmp(v, L"switch to ") == 0 || wcscmp(v, L"focus ") == 0 || wcscmp(v, L"go to ") == 0);
            break;
        }
    }
    if (target.empty() && lc.size() >= 3) {
        for (const auto& sm : kSites) {
            if (lc == sm.kw) { LaunchUrlInSelectedBrowser(sm.url, targetBrowserExe, targetBrowserHint); outOutcome = std::wstring(L"Opened ") + sm.label; return true; }
        }
        target = lc;
    }

    if (!target.empty()) {
        for (const wchar_t* lead : {L"the ", L"my ", L"app "}) {
            if (target.rfind(lead, 0) == 0) target = TrimW(target.substr(wcslen(lead)));
        }
        for (const wchar_t* tail : {L" application", L" program", L" app"}) {
            size_t tlen = wcslen(tail);
            if (target.size() > tlen && target.compare(target.size() - tlen, tlen, tail) == 0) {
                target = TrimW(target.substr(0, target.size() - tlen));
            }
        }

        for (const wchar_t* tld : {L".com", L".org", L".net", L".io", L".ai", L".in", L".dev", L".edu"}) {
            if (target.find(tld) != std::wstring::npos && target.find(L' ') == std::wstring::npos) {
                std::wstring url = (target.rfind(L"http", 0) == 0) ? target : (L"https://" + target);
                LaunchUrlInSelectedBrowser(url, targetBrowserExe, targetBrowserHint);
                outOutcome = L"Opened " + target;
                return true;
            }
        }

        for (const auto& sm : kSites) {
            if (target == sm.kw) {
                LaunchUrlInSelectedBrowser(sm.url, targetBrowserExe, targetBrowserHint);
                outOutcome = std::wstring(L"Opened ") + sm.label;
                return true;
            }
        }

        if (preferSwitchOnly && CloseOrControlRunningApp(target, L"focus", outOutcome)) {
            return true;
        }

        std::wstring sqT = SquashAlnumW(target);
        if (sqT.size() >= 2) {
            const auto& catalog = GetInstalledAppsCatalog();
            double bestScore = 0.0;
            const DiscoveredApp* bestApp = nullptr;
            for (const auto& ap : catalog) {
                if (ap.norm == sqT) { bestApp = &ap; bestScore = 1.0; break; }
                double score = 0.0;
                if (sqT.size() >= 3 && ap.norm.find(sqT) != std::wstring::npos) {
                    score = 0.84 + 0.12 * (static_cast<double>(sqT.size()) / static_cast<double>(ap.norm.size()));
                } else if (ap.norm.size() >= 4 && sqT.find(ap.norm) != std::wstring::npos) {
                    score = 0.78;
                } else if (sqT.size() >= 4) {
                    size_t mx = std::max(sqT.size(), ap.norm.size());
                    score = 1.0 - static_cast<double>(LevDistW(sqT, ap.norm)) / static_cast<double>(mx);
                }
                if (score > bestScore) { bestScore = score; bestApp = &ap; }
            }
            if (bestApp && bestScore >= 0.65) {
                LaunchTargetToFront(bestApp->cmd, bestApp->focusHint, bestApp->args);
                outOutcome = L"Opened " + bestApp->label;
                return true;
            }
        }

        if (CloseOrControlRunningApp(target, L"focus", outOutcome)) return true;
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

    // Auto-gain boost for quiet mics (e.g. -37dB Bluetooth HFP) while rejecting dead/muted mics (< peak 85)
    int16_t peak = 0;
    for (int16_t v : samples) {
        int16_t av = (v < 0) ? (v == -32768 ? 32767 : -v) : v;
        if (av > peak) peak = av;
    }
    if (peak < 85) {
        PlayOutcomeChimeAsync(true);
        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastReply_ = L"Mic muted or too quiet — check input device or earbuds.";
            lastAction_ = L"No clear mic input";
        }
        NotifyChanged();
        return;
    }
    if (peak < 14000) {
        float gain = std::min(16.0f, 18000.0f / static_cast<float>(peak));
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
            if (HttpPostMultipartAudioCompat(L"api.openai.com", L"/v1/audio/transcriptions", "whisper-1", key, wavBytes, t8))
                transcript = TrimW(Utf8ToWide(t8));
        } else if (prv == AiProvider::Groq) {
            std::string t8;
            if (HttpPostMultipartAudioCompat(L"api.groq.com", L"/openai/v1/audio/transcriptions", "whisper-large-v3-turbo", key, wavBytes, t8))
                transcript = TrimW(Utf8ToWide(t8));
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
                PlayOutcomeChimeAsync(false);
                if (cb_.showToast) cb_.showToast(L"Pasted dictation");
            } else {
                PlayOutcomeChimeAsync(true);
                if (cb_.showToast) cb_.showToast(L"Dictation ready (focus text box)");
            }
        } else {
            PlayOutcomeChimeAsync(true);
            if (cb_.showToast) cb_.showToast(wErr == L"whisper_not_installed" ? L"Install Whisper in AI -> Setup" : L"No speech heard");
        }
        NotifyChanged();
        return;
    }

    if (!transcript.empty()) {
        std::wstring reflexOut;
        if (TryLocalReflex(transcript, reflexOut)) {
            PlayOutcomeChimeAsync(false);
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
            PlayOutcomeChimeAsync(true);
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            lastPrompt_ = transcript;
            lastReply_ = L"Heard: \"" + transcript + L"\" — Paste a Groq/Gemini/OpenAI/Claude key in AI -> Setup & Keys for AI answers.";
            NotifyChanged();
            return;
        }
        SubmitAsk(transcript);
    } else {
        PlayOutcomeChimeAsync(true);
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
        outResponse = L"No API key configured. Copy your Groq/Gemini/OpenAI/Claude key and click 'Paste Key' in AI -> Setup (local reflexes still work!).";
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
    } else if (prv == AiProvider::OpenAI || prv == AiProvider::Groq) {
        bool hasImg = (imageBytes && !imageBytes->empty() && imageMime);
        std::wstring activeModel = (prv == AiProvider::Groq && model == L"llama-3.1-8b-instant")
                                       ? L"qwen/qwen3.8-27b"
                                       : model;
        auto sendOpenAiCompat = [&](const std::wstring& useModel, bool allowImage, const char* extraJson) {
            std::string c = "[{\"type\":\"text\",\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
            if (allowImage && hasImg) {
                c += ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:" + std::string(imageMime) + ";base64," + Base64Encode(imageBytes->data(), imageBytes->size()) + "\"}}";
            }
            c += "]";
            std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(useModel)) +
                                  "\",\"temperature\":0.2,\"max_tokens\":380" + std::string(extraJson) +
                                  ",\"messages\":[{\"role\":\"system\",\"content\":\"" +
                                  JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\"},{\"role\":\"user\",\"content\":" + c + "}]}";
            const wchar_t* host = (prv == AiProvider::Groq) ? L"api.groq.com" : L"api.openai.com";
            const wchar_t* ep = (prv == AiProvider::Groq) ? L"/openai/v1/chat/completions" : L"/v1/chat/completions";
            return HttpPostJson(host, INTERNET_DEFAULT_HTTPS_PORT, true, ep,
                                L"Authorization: Bearer " + key + L"\r\n", payload, resp, status);
        };
        ok = sendOpenAiCompat(activeModel, hasImg, "");
        if (!ok && prv == AiProvider::Groq && hasImg && (status == 413 || status == 429)) {
            ok = sendOpenAiCompat(activeModel, false, "");
        }
        if (!ok && prv == AiProvider::Groq && (status == 404 || status == 429) && activeModel != L"openai/gpt-oss-20b") {
            ok = sendOpenAiCompat(L"openai/gpt-oss-20b", false, ",\"reasoning_effort\":\"low\"");
        }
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
        PlayOutcomeChimeAsync(false);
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

        // Live screen vision + UIA controls capture (automatically excludes FluidicIsland & respects password fields!)
        ScreenContextSnapshot scr;
        if (!isCoach && overlay_) {
            overlay_->CaptureScreenForAssistant(notifyHwnd_, scr);
        }

        std::wstring sysPrompt;
        if (isCoach) {
            sysPrompt = L"You are Nūs-style speaking coach inside FluidicIsland. Reply concisely in format:\nSTRENGTH|<one exact thing the speaker did well>\nTIP|<one practical suggestion for next try>\n<short conversational prompt>";
        } else if (handsOn) {
            sysPrompt = L"You are FluidicIsland assistant seeing the user's active screen + Vault context. "
                        L"Reply concisely in 1-2 short sentences. For basic app, website, or shortcut opens, optionally append ONLY simple reliable actions:\n"
                        L"ACTION|open|<app.exe or https url or uri>|<optional url or arg>\n"
                        L"ACTION|key|<enter|tab|esc|ctrl+t|ctrl+w|ctrl+tab|f5>\n"
                        L"If a task needs multi-step in-app UI clicking/automation that isn't supported, honestly say so concisely instead of pretending.";
        } else {
            sysPrompt = L"You are FluidicIsland AI, a crisp local-first Windows assistant seeing the user's live screen. Use screen/Vault context when relevant. Reply concisely in 2-3 crisp sentences.";
        }

        std::wstring userPrompt = clean;
        if (!scr.windowTitle.empty() || scr.blockedPassword) {
            userPrompt += L"\n\n[Active Screen]";
            if (!scr.windowTitle.empty()) userPrompt += L"\nWindow: " + scr.windowTitle;
            if (scr.blockedPassword) userPrompt += L"\n[Screen image redacted: password field active]";
        }
        if (!vaultCtx.empty()) userPrompt += L"\n\n[Local Vault Context]\n" + vaultCtx;

        const std::vector<uint8_t>* imgPtr = (!scr.blockedPassword && !scr.jpegBytes.empty()) ? &scr.jpegBytes : nullptr;
        std::wstring answer;
        bool ok = CallAiTextOrVision(sysPrompt, userPrompt, imgPtr, imgPtr ? "image/jpeg" : nullptr, nullptr, nullptr, answer);

        std::vector<HandsStep> steps;
        std::wstring displayReply;
        std::wstringstream ss(answer);
        std::wstring line;
        while (std::getline(ss, line)) {
            std::wstring tl = TrimW(line);
            while (!tl.empty() && (tl.front() == L'`' || tl.front() == L'-' || tl.front() == L'*' || tl.front() == L' ')) tl.erase(tl.begin());
            while (!tl.empty() && (tl.back() == L'`' || tl.back() == L' ')) tl.pop_back();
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
                    std::wstring kind = ToLowerW(f[1]);
                    if (kind == L"open" || kind == L"key" || kind == L"wait") {
                        HandsStep hs;
                        hs.kind = kind;
                        hs.arg1 = TrimW(f[2]);
                        if (f.size() >= 4) hs.arg2 = TrimW(f[3]);
                        steps.push_back(std::move(hs));
                    }
                }
            } else if (!tl.empty()) {
                if (!displayReply.empty()) displayReply += L"\n";
                displayReply += tl;
            }
        }
        if (displayReply.empty()) {
            displayReply = steps.empty() ? answer : (L"Opened " + steps[0].arg1);
        }

        std::wstring lowDisp = ToLowerW(displayReply);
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
            bool looksRefusal = (!ok) || (lowDisp.find(L"cannot ") != std::wstring::npos || lowDisp.find(L"can't ") != std::wstring::npos || lowDisp.find(L"not supported") != std::wstring::npos);
            PlayOutcomeChimeAsync(looksRefusal);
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
    if (cb_.switchTab) cb_.switchTab(0); // Open AI Ask tab
    NotifyChanged();
}

// --- Phase 4: Hands Automation + Mandatory Ask-First Gate ---
bool AssistantEngine::IsDangerousHandsStep(const HandsStep& st, std::wstring& outReason) {
    std::wstring targetLow = ToLowerW(st.arg1 + L" " + st.arg2);
    if (st.kind == L"click" || st.kind == L"doubleclick" || st.kind == L"rightclick") {
        static const wchar_t* kDanger[] = {L"send", L"submit", L"post", L"publish", L"delete", L"remove", L"pay", L"purchase", L"checkout", L"confirm", L"transfer", L"reply"};
        for (const wchar_t* d : kDanger) {
            if (targetLow.find(d) != std::wstring::npos) {
                outReason = L"This action looks like it sends, submits, deletes, or pays.";
                return true;
            }
        }
    }
    if (st.kind == L"key" && ToLowerW(st.arg1) == L"enter") {
        // Allow Enter cleanly unless target specifically indicates send/submit/pay
        if (targetLow.find(L"send") != std::wstring::npos || targetLow.find(L"submit") != std::wstring::npos || targetLow.find(L"pay") != std::wstring::npos) {
            outReason = L"Confirm pressing Enter on a send/submit control.";
            return true;
        }
    }
    if (st.kind == L"type") {
        if (st.arg1.find(L'@') != std::wstring::npos || targetLow.find(L"email") != std::wstring::npos ||
            targetLow.find(L"password") != std::wstring::npos) {
            outReason = L"Typing an email or sensitive address.";
            return true;
        }
    }
    return false;
}

bool AssistantEngine::ExecuteSingleHandsStep(const HandsStep& st) {
    auto parseXY = [](const std::wstring& s, int& ox, int& oy) -> bool {
        size_t comma = s.find(L',');
        if (comma == std::wstring::npos) return false;
        ox = _wtoi(s.substr(0, comma).c_str());
        oy = _wtoi(s.substr(comma + 1).c_str());
        return (ox > -32000 && oy > -32000 && (ox != 0 || oy != 0));
    };
    auto clickAt = [](int x, int y, bool dbl, bool right) {
        HWND atPt = WindowFromPoint({x, y});
        if (atPt) {
            HWND root = GetAncestor(atPt, GA_ROOT);
            if (root && !IsFluidicOwnWindow(root)) ForceBringToFront(root);
        }
        SetCursorPos(x, y);
        Sleep(35);
        DWORD downFlag = right ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN;
        DWORD upFlag   = right ? MOUSEEVENTF_RIGHTUP   : MOUSEEVENTF_LEFTUP;
        INPUT ins[2]{};
        ins[0].type = INPUT_MOUSE; ins[0].mi.dwFlags = downFlag;
        ins[1].type = INPUT_MOUSE; ins[1].mi.dwFlags = upFlag;
        SendInput(2, ins, sizeof(INPUT));
        if (dbl) {
            Sleep(45);
            SendInput(2, ins, sizeof(INPUT));
        }
    };

    if (st.kind == L"open") {
        std::wstring hint = (st.arg1.rfind(L"http", 0) == 0) ? L"browser" : fs::path(st.arg1).stem().wstring();
        LaunchTargetToFront(st.arg1, hint, st.arg2);
        Sleep(350);
        return true;
    }
    if (st.kind == L"findclick") {
        HWND fg = FindTopmostExternalWindow();
        POINT pt{};
        if (fg && ScreenOverlay::FindElementPointByName(fg, st.arg1, pt)) {
            clickAt(pt.x, pt.y, false, false);
            Sleep(140);
            return true;
        }
        return false;
    }
    if (st.kind == L"click" || st.kind == L"doubleclick" || st.kind == L"rightclick") {
        int x = st.xPx, y = st.yPx;
        if (x == 0 && y == 0) parseXY(st.arg1, x, y);
        if (x != 0 || y != 0) {
            clickAt(x, y, st.kind == L"doubleclick", st.kind == L"rightclick");
            Sleep(140);
            return true;
        }
        HWND fg = FindTopmostExternalWindow();
        POINT pt{};
        std::wstring q = !st.arg2.empty() ? st.arg2 : st.arg1;
        if (fg && !q.empty() && ScreenOverlay::FindElementPointByName(fg, q, pt)) {
            clickAt(pt.x, pt.y, st.kind == L"doubleclick", st.kind == L"rightclick");
            Sleep(140);
            return true;
        }
        return false;
    }
    if (st.kind == L"type") {
        int tx = 0, ty = 0;
        if (parseXY(st.arg2, tx, ty)) {
            clickAt(tx, ty, false, false);
            Sleep(95);
        } else if (!st.arg2.empty()) {
            HWND fg = FindTopmostExternalWindow();
            POINT pt{};
            if (fg && ScreenOverlay::FindElementPointByName(fg, st.arg2, pt)) {
                clickAt(pt.x, pt.y, false, false);
                Sleep(95);
            } else if (fg) { ForceBringToFront(fg); Sleep(55); }
        } else {
            HWND fg = FindTopmostExternalWindow();
            if (fg) { ForceBringToFront(fg); Sleep(55); }
        }
        bool isPwd = false;
        HWND fg = nullptr;
        if (!ScreenOverlay::IsFocusedElementEditable(isPwd, fg) || isPwd) {
            if (isPwd) return false;
        }
        SendUnicodeString(st.arg1);
        Sleep(120);
        return true;
    }
    if (st.kind == L"scroll") {
        HWND fg = FindTopmostExternalWindow();
        if (fg) { ForceBringToFront(fg); Sleep(45); }
        int notches = std::clamp(st.arg2.empty() ? 3 : _wtoi(st.arg2.c_str()), 1, 15);
        bool isUp = (ToLowerW(st.arg1) == L"up");
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = static_cast<DWORD>((isUp ? 120 : -120) * notches);
        SendInput(1, &in, sizeof(INPUT));
        Sleep(120);
        return true;
    }
    if (st.kind == L"key") {
        HWND fg = FindTopmostExternalWindow();
        if (fg) { ForceBringToFront(fg); Sleep(45); }
        std::wstring k = ToLowerW(st.arg1);
        if      (k == L"enter" || k == L"return") SendKeyChord(0, VK_RETURN);
        else if (k == L"tab")       SendKeyChord(0, VK_TAB);
        else if (k == L"esc" || k == L"escape") SendKeyChord(0, VK_ESCAPE);
        else if (k == L"space")     SendKeyChord(0, VK_SPACE);
        else if (k == L"backspace") SendKeyChord(0, VK_BACK);
        else if (k == L"delete" || k == L"del") SendKeyChord(0, VK_DELETE);
        else if (k == L"up")        SendKeyChord(0, VK_UP);
        else if (k == L"down")      SendKeyChord(0, VK_DOWN);
        else if (k == L"left")      SendKeyChord(0, VK_LEFT);
        else if (k == L"right")     SendKeyChord(0, VK_RIGHT);
        else if (k == L"home")      SendKeyChord(0, VK_HOME);
        else if (k == L"end")       SendKeyChord(0, VK_END);
        else if (k == L"pgup" || k == L"pageup")     SendKeyChord(0, VK_PRIOR);
        else if (k == L"pgdn" || k == L"pagedown")   SendKeyChord(0, VK_NEXT);
        else if (k == L"f5")        SendKeyChord(0, VK_F5);
        else if (k == L"f11")       SendKeyChord(0, VK_F11);
        else if (k == L"ctrl+t")    SendKeyChord(VK_CONTROL, 'T');
        else if (k == L"ctrl+w")    SendKeyChord(VK_CONTROL, 'W');
        else if (k == L"ctrl+shift+w") SendKeyChord(VK_CONTROL, 'W', VK_SHIFT);
        else if (k == L"ctrl+k")    SendKeyChord(VK_CONTROL, 'K');
        else if (k == L"ctrl+e")    SendKeyChord(VK_CONTROL, 'E');
        else if (k == L"ctrl+l")    SendKeyChord(VK_CONTROL, 'L');
        else if (k == L"ctrl+a")    SendKeyChord(VK_CONTROL, 'A');
        else if (k == L"ctrl+c")    SendKeyChord(VK_CONTROL, 'C');
        else if (k == L"ctrl+v")    SendKeyChord(VK_CONTROL, 'V');
        else if (k == L"ctrl+s")    SendKeyChord(VK_CONTROL, 'S');
        else if (k == L"ctrl+f")    SendKeyChord(VK_CONTROL, 'F');
        else if (k == L"ctrl+z")    SendKeyChord(VK_CONTROL, 'Z');
        else if (k == L"ctrl+enter") SendKeyChord(VK_CONTROL, VK_RETURN);
        else if (k == L"alt+left")  SendKeyChord(VK_MENU, VK_LEFT);
        else if (k == L"alt+right") SendKeyChord(VK_MENU, VK_RIGHT);
        else if (k == L"alt+f4")    SendKeyChord(VK_MENU, VK_F4);
        Sleep(140);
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
                    PlayOutcomeChimeAsync(false);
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
    StopLiveCopilot();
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

// --- Cheating-Daddy Live Copilot (Loopback + Optional Mic + Rolling Transcript + SSE Streaming) ---
void AssistantEngine::ToggleLiveCopilot() {
    bool active = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        active = copilot_.active;
    }
    if (active) StopLiveCopilot();
    else StartLiveCopilot();
}

void AssistantEngine::SetCopilotProfile(int profile) {
    std::lock_guard<std::mutex> lk(mu_);
    copilot_.profile = std::clamp(profile, 0, 5);
    NotifyChanged();
}

void AssistantEngine::CycleCopilotProfile() {
    std::lock_guard<std::mutex> lk(mu_);
    copilot_.profile = (copilot_.profile + 1) % 6;
    NotifyChanged();
}

void AssistantEngine::ToggleCopilotIncludeMic() {
    std::lock_guard<std::mutex> lk(mu_);
    copilot_.includeMic = !copilot_.includeMic;
    NotifyChanged();
}

void AssistantEngine::ToggleCopilotAutoAnswer() {
    std::lock_guard<std::mutex> lk(mu_);
    copilot_.autoAnswer = !copilot_.autoAnswer;
    NotifyChanged();
}

void AssistantEngine::ScrollCopilotAnswer(float deltaDip) {
    std::lock_guard<std::mutex> lk(mu_);
    copilot_.answerScroll = std::max(0.0f, copilot_.answerScroll + deltaDip);
    NotifyChanged();
}

void AssistantEngine::OpenCopilotContextFile() {
    std::wstring path = GetDataDir() + L"\\copilot_context.txt";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream out(fs::path(path), std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out << "# Paste your resume summary, role description, product notes, or custom instructions here.\n"
                   "# FluidicIsland Live Copilot automatically uses this context in Interview, Coding, Sales, and Custom modes.\n";
        }
    }
    AllowSetForegroundWindow(ASFW_ANY);
    ShellExecuteW(nullptr, L"open", L"notepad.exe", path.c_str(), nullptr, SW_SHOWNORMAL);
}

void AssistantEngine::StartLiveCopilot() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (copilot_.active) return;
        copilot_.active = true;
        copilot_.streaming = false;
        copilot_.answerScroll = 0.0f;
        copilot_.statusText = L"Listening (System Audio)...";
        if (copilot_.liveAnswer.empty()) {
            copilot_.liveAnswer = L"Listening to Zoom/Meet/Teams/System audio... Questions auto-stream answers here, or press Analyze Screen.";
        }
    }
    copilotStopEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    copilotThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<AssistantEngine*>(p)->CopilotLoopbackThread();
        return 0;
    }, this, 0, nullptr);
    NotifyChanged();
}

void AssistantEngine::StopLiveCopilot() {
    copilotStreamGen_.fetch_add(1);
    HANDLE stopEv = copilotStopEv_;
    HANDLE th = copilotThread_;
    copilotStopEv_ = nullptr;
    copilotThread_ = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        copilot_.active = false;
        copilot_.streaming = false;
        copilot_.statusText = L"Idle · Loopback Ready";
    }
    if (stopEv) SetEvent(stopEv);
    if (th) {
        WaitForSingleObject(th, 1500);
        CloseHandle(th);
    }
    if (stopEv) CloseHandle(stopEv);
    NotifyChanged();
}

bool AssistantEngine::StreamAiChat(const std::wstring& systemPrompt, const std::wstring& userPrompt,
                                   const std::vector<uint8_t>* imgJpeg, uint64_t genId,
                                   const std::function<void(const std::wstring&)>& onAccumulated) {
    AiProvider prv;
    std::wstring model, key;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prv = provider_;
        model = modelName_;
        key = apiKey_;
    }
    if (prv != AiProvider::OllamaLocal && key.empty()) return false;

    std::string accUtf8;
    bool gotToken = false;
    DWORD status = 0;
    bool ok = false;
    auto pushTok = [&](const std::string& delta) -> bool {
        if (shuttingDown_ || genId != copilotStreamGen_.load()) return false;
        if (!delta.empty()) {
            gotToken = true;
            accUtf8 += delta;
            onAccumulated(Utf8ToWide(accUtf8));
        }
        return true;
    };

    if (prv == AiProvider::OpenAI || prv == AiProvider::Groq) {
        bool hasImg = (imgJpeg && !imgJpeg->empty());
        std::wstring useModel = (prv == AiProvider::Groq && model == L"llama-3.1-8b-instant")
                              ? L"qwen/qwen3.8-27b" : model;
        std::string c = "[{\"type\":\"text\",\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (hasImg && prv == AiProvider::OpenAI) {
            c += ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64," + Base64Encode(imgJpeg->data(), imgJpeg->size()) + "\"}}";
        }
        c += "]";
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(useModel)) +
                              "\",\"stream\":true,\"temperature\":0.25,\"max_tokens\":460"
                              ",\"messages\":[{\"role\":\"system\",\"content\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\"},{\"role\":\"user\",\"content\":" + c + "}]}";
        const wchar_t* host = (prv == AiProvider::Groq) ? L"api.groq.com" : L"api.openai.com";
        const wchar_t* ep = (prv == AiProvider::Groq) ? L"/openai/v1/chat/completions" : L"/v1/chat/completions";
        ok = HttpPostStreamLines(host, INTERNET_DEFAULT_HTTPS_PORT, true, ep,
            L"Authorization: Bearer " + key + L"\r\n", payload,
            [&](const std::string& line) -> bool {
                if (line.rfind("data:", 0) != 0) return true;
                std::string d = line.substr(5);
                if (d.find("[DONE]") != std::string::npos) return false;
                size_t dpos = d.find("\"delta\"");
                if (dpos == std::string::npos) dpos = 0;
                std::string tok;
                if (ExtractJsonStringField(d, "content", tok, dpos)) return pushTok(tok);
                return true;
            }, status);
    } else if (prv == AiProvider::Gemini) {
        std::wstring path = L"/v1beta/models/" + model + L":streamGenerateContent?alt=sse&key=" + key;
        std::string parts = "{\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (imgJpeg && !imgJpeg->empty()) {
            parts += ",{\"inlineData\":{\"mimeType\":\"image/jpeg\",\"data\":\"" + Base64Encode(imgJpeg->data(), imgJpeg->size()) + "\"}}";
        }
        std::string payload = "{\"systemInstruction\":{\"parts\":[{\"text\":\"" + JsonEscapeUtf8(WideToUtf8(systemPrompt)) +
                              "\"}]},\"contents\":[{\"parts\":[" + parts + "]}],\"generationConfig\":{\"temperature\":0.25}}";
        ok = HttpPostStreamLines(L"generativelanguage.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, true, path, L"", payload,
            [&](const std::string& line) -> bool {
                if (line.rfind("data:", 0) != 0) return true;
                std::string d = line.substr(5);
                std::string tok;
                if (ExtractJsonStringField(d, "text", tok)) return pushTok(tok);
                return true;
            }, status);
    } else if (prv == AiProvider::Anthropic) {
        std::string content = "[{\"type\":\"text\",\"text\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}";
        if (imgJpeg && !imgJpeg->empty()) {
            content += ",{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"image/jpeg\",\"data\":\"" + Base64Encode(imgJpeg->data(), imgJpeg->size()) + "\"}}";
        }
        content += "]";
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(model)) + "\",\"stream\":true,\"max_tokens\":520,\"system\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\",\"messages\":[{\"role\":\"user\",\"content\":" + content + "}]}";
        ok = HttpPostStreamLines(L"api.anthropic.com", INTERNET_DEFAULT_HTTPS_PORT, true, L"/v1/messages",
            L"x-api-key: " + key + L"\r\nanthropic-version: 2023-06-01\r\n", payload,
            [&](const std::string& line) -> bool {
                if (line.rfind("data:", 0) != 0) return true;
                std::string d = line.substr(5);
                size_t dpos = d.find("\"delta\"");
                if (dpos == std::string::npos) return true;
                std::string tok;
                if (ExtractJsonStringField(d, "text", tok, dpos)) return pushTok(tok);
                return true;
            }, status);
    } else {
        std::string payload = "{\"model\":\"" + JsonEscapeUtf8(WideToUtf8(model)) + "\",\"stream\":true,\"messages\":[{\"role\":\"system\",\"content\":\"" +
                              JsonEscapeUtf8(WideToUtf8(systemPrompt)) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscapeUtf8(WideToUtf8(userPrompt)) + "\"}]}";
        ok = HttpPostStreamLines(L"127.0.0.1", 11434, false, L"/api/chat", L"", payload,
            [&](const std::string& line) -> bool {
                size_t mpos = line.find("\"message\"");
                std::string tok;
                if (mpos != std::string::npos && ExtractJsonStringField(line, "content", tok, mpos)) return pushTok(tok);
                return true;
            }, status);
    }

    if (!gotToken) {
        std::wstring fallback;
        if (CallAiTextOrVision(systemPrompt, userPrompt, imgJpeg, imgJpeg ? "image/jpeg" : nullptr, nullptr, nullptr, fallback)) {
            onAccumulated(fallback);
            return true;
        }
        return false;
    }
    return ok && gotToken;
}

void AssistantEngine::StreamCopilotAnswer(const std::wstring& promptText, bool attachScreen) {
    uint64_t genId = copilotStreamGen_.fetch_add(1) + 1;
    std::thread([this, promptText, attachScreen, genId]() {
        int profile = 0;
        std::wstring transcriptBlock;
        {
            std::lock_guard<std::mutex> lk(mu_);
            profile = copilot_.profile;
            copilot_.streaming = true;
            copilot_.answerScroll = 0.0f;
            copilot_.statusText = L"Streaming answer...";
            copilot_.liveAnswer.clear();
            for (const auto& h : copilotHistory_) {
                transcriptBlock += h + L"\n";
            }
        }
        NotifyChanged();

        ScreenContextSnapshot scr;
        std::wstring ocrTxt;
        if (attachScreen && overlay_) {
            overlay_->CaptureScreenForAssistant(notifyHwnd_, scr);
            if (!scr.jpegBytes.empty()) {
                ocrTxt = TrimW(OcrFromJpegBytes(scr.jpegBytes));
            }
        }

        std::wstring sys = BuildCopilotProfilePrompt(profile, LoadCopilotContextText());
        std::wstring userMsg;
        if (!transcriptBlock.empty()) userMsg += L"Recent live conversation:\n" + transcriptBlock + L"\n";
        if (!scr.windowTitle.empty()) userMsg += L"Active window: " + scr.windowTitle + L"\n";
        if (!ocrTxt.empty()) userMsg += L"Visible screen text (OCR):\n" + ocrTxt.substr(0, 2600) + L"\n\n";
        if (!promptText.empty()) userMsg += L"Respond to: " + promptText;
        else userMsg += L"Analyze the screen & recent question and give the best concise answer.";

        auto lastPush = std::chrono::steady_clock::now();
        bool ok = StreamAiChat(sys, userMsg, (scr.jpegBytes.empty() ? nullptr : &scr.jpegBytes), genId,
            [&](const std::wstring& full) {
                if (genId != copilotStreamGen_.load()) return;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    copilot_.liveAnswer = full;
                }
                auto now = std::chrono::steady_clock::now();
                if (now - lastPush >= std::chrono::milliseconds(45)) {
                    lastPush = now;
                    NotifyChanged();
                }
            });

        if (genId == copilotStreamGen_.load()) {
            std::lock_guard<std::mutex> lk(mu_);
            copilot_.streaming = false;
            copilot_.statusText = copilot_.active ? L"Listening (System Audio)..." : L"Idle · Loopback Ready";
            if (!ok && copilot_.liveAnswer.empty()) {
                copilot_.liveAnswer = L"Configure Groq / Gemini / OpenAI / Claude / Ollama in AI -> Setup to stream live answers.";
            }
        }
        NotifyChanged();
    }).detach();
}

void AssistantEngine::TranscribeAndHandleUtterance(std::vector<int16_t> samples, const std::wstring& speakerLabel) {
    if (samples.size() < 3200 || shuttingDown_) return;
    int16_t peak = 0;
    for (int16_t v : samples) {
        int16_t av = (v < 0) ? (v == -32768 ? 32767 : -v) : v;
        if (av > peak) peak = av;
    }
    if (peak < 180) return;
    if (peak < 12000) {
        float gain = std::min(12.0f, 16000.0f / static_cast<float>(peak));
        for (auto& v : samples) {
            v = static_cast<int16_t>(std::clamp(static_cast<int32_t>(std::lround(v * gain)), -32767, 32767));
        }
    }

    std::wstring txt, wErr;
    if (whisper_.IsAvailable()) whisper_.TranscribePcm16(samples, false, txt, wErr);
    if (txt.empty()) {
        AiProvider prv; std::wstring key;
        { std::lock_guard<std::mutex> lk(mu_); prv = provider_; key = apiKey_; }
        if (!key.empty() && prv != AiProvider::OllamaLocal) {
            auto wav = BuildWavFromPcm16(samples, 16000);
            std::string t8;
            if (prv == AiProvider::Groq) HttpPostMultipartAudioCompat(L"api.groq.com", L"/openai/v1/audio/transcriptions", "whisper-large-v3-turbo", key, wav, t8);
            else if (prv == AiProvider::OpenAI) HttpPostMultipartAudioCompat(L"api.openai.com", L"/v1/audio/transcriptions", "whisper-1", key, wav, t8);
            else if (prv == AiProvider::Gemini) {
                std::wstring gTxt;
                CallAiTextOrVision(L"Transcribe exact spoken words only.", L"Transcribe.", nullptr, nullptr, &wav, "audio/wav", gTxt);
                t8 = WideToUtf8(gTxt);
            }
            txt = TrimW(Utf8ToWide(t8));
        }
    }
    txt = TrimW(txt);
    if (txt.size() < 4 || shuttingDown_) return;

    bool triggerAuto = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!copilot_.active) return;
        copilotHistory_.push_back(L"[" + speakerLabel + L"]: " + txt);
        while (copilotHistory_.size() > 10) copilotHistory_.erase(copilotHistory_.begin());
        copilot_.liveTranscript.clear();
        for (size_t i = (copilotHistory_.size() > 3 ? copilotHistory_.size() - 3 : 0); i < copilotHistory_.size(); i++) {
            if (!copilot_.liveTranscript.empty()) copilot_.liveTranscript += L"\n";
            copilot_.liveTranscript += copilotHistory_[i];
        }
        int words = 1;
        for (wchar_t ch : txt) if (ch == L' ') words++;
        triggerAuto = copilot_.autoAnswer && (speakerLabel != L"You") && (words >= 4) && !copilot_.streaming;
    }
    NotifyChanged();
    if (triggerAuto) {
        StreamCopilotAnswer(txt, false);
    }
}

void AssistantEngine::CopilotLoopbackThread() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(IMMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.Put()))) || !en) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return;
    }

    auto openLoopback = [&](ComPtr<IAudioClient>& outAc, ComPtr<IAudioCaptureClient>& outCap) -> bool {
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, dev.Put())) || !dev) return false;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(outAc.Put()))) || !outAc) return false;
        WAVEFORMATEX wfx{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
        if (FAILED(outAc->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     10000000, 0, &wfx, nullptr))) return false;
        if (FAILED(outAc->GetService(IID_PPV_ARGS(outCap.Put()))) || !outCap) return false;
        return SUCCEEDED(outAc->Start());
    };

    ComPtr<IAudioClient> acLoop;
    ComPtr<IAudioCaptureClient> capLoop;
    if (!openLoopback(acLoop, capLoop)) {
        std::lock_guard<std::mutex> lk(mu_);
        copilot_.statusText = L"Loopback unavailable (no render device)";
        copilot_.active = false;
        NotifyChanged();
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return;
    }

    ComPtr<IAudioClient> acMic;
    ComPtr<IAudioCaptureClient> capMic;
    auto ensureMic = [&]() {
        bool wantMic = false;
        { std::lock_guard<std::mutex> lk(mu_); wantMic = copilot_.includeMic; }
        if (!wantMic) {
            if (acMic) { acMic->Stop(); capMic.Reset(); acMic.Reset(); }
            return;
        }
        if (capMic) return;
        ComPtr<IMMDevice> mdev;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, mdev.Put())) && mdev) {
            if (SUCCEEDED(mdev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(acMic.Put()))) && acMic) {
                WAVEFORMATEX wfx{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
                if (SUCCEEDED(acMic->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                              AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                              10000000, 0, &wfx, nullptr)) &&
                    SUCCEEDED(acMic->GetService(IID_PPV_ARGS(capMic.Put()))) && capMic) {
                    acMic->Start();
                } else {
                    capMic.Reset(); acMic.Reset();
                }
            }
        }
    };

    struct VadStream {
        std::vector<int16_t> buf;
        bool inSpeech = false;
        DWORD lastVoiceTick = 0;
        DWORD speechStartTick = 0;
    } loopVad, micVad;

    auto feedVad = [&](VadStream& vad, const int16_t* data, UINT32 n, const std::wstring& spk) {
        if (!data || n == 0) return;
        double sum = 0.0;
        for (UINT32 i = 0; i < n; i++) sum += std::abs(static_cast<int32_t>(data[i]));
        double avg = sum / static_cast<double>(n);
        DWORD now = GetTickCount();
        bool voiced = (avg > 210.0);
        if (voiced) {
            if (!vad.inSpeech) { vad.inSpeech = true; vad.speechStartTick = now; }
            vad.lastVoiceTick = now;
        }
        if (vad.inSpeech) {
            vad.buf.insert(vad.buf.end(), data, data + n);
            bool silenceDone = !voiced && (now - vad.lastVoiceTick >= 850);
            bool maxChunk = (now - vad.speechStartTick >= 6800);
            if (silenceDone || maxChunk) {
                bool enough = (vad.buf.size() >= 10400); // >= 0.65s
                auto utt = std::move(vad.buf);
                vad.buf.clear();
                vad.inSpeech = false;
                if (enough) {
                    std::thread([this, u = std::move(utt), spk]() mutable {
                        TranscribeAndHandleUtterance(std::move(u), spk);
                    }).detach();
                }
            }
        }
    };

    while (!shuttingDown_ && WaitForSingleObject(copilotStopEv_, 18) == WAIT_TIMEOUT) {
        ensureMic();
        UINT32 pkt = 0;
        while (capLoop && SUCCEEDED(capLoop->GetNextPacketSize(&pkt)) && pkt > 0) {
            BYTE* pData = nullptr; UINT32 nf = 0; DWORD flags = 0;
            if (SUCCEEDED(capLoop->GetBuffer(&pData, &nf, &flags, nullptr, nullptr))) {
                if (nf > 0 && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) && pData) {
                    feedVad(loopVad, reinterpret_cast<const int16_t*>(pData), nf, L"Speaker");
                } else if (nf > 0 && loopVad.inSpeech) {
                    std::vector<int16_t> zeros(nf, 0);
                    feedVad(loopVad, zeros.data(), nf, L"Speaker");
                }
                capLoop->ReleaseBuffer(nf);
            }
        }
        while (capMic && SUCCEEDED(capMic->GetNextPacketSize(&pkt)) && pkt > 0) {
            BYTE* pData = nullptr; UINT32 nf = 0; DWORD flags = 0;
            if (SUCCEEDED(capMic->GetBuffer(&pData, &nf, &flags, nullptr, nullptr))) {
                if (nf > 0 && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) && pData) {
                    feedVad(micVad, reinterpret_cast<const int16_t*>(pData), nf, L"You");
                }
                capMic->ReleaseBuffer(nf);
            }
        }
    }

    if (acLoop) acLoop->Stop();
    if (acMic) acMic->Stop();
    if (SUCCEEDED(hrCo)) CoUninitialize();
}

void AssistantEngine::TriggerCopilotScreenAsk() {
    StreamCopilotAnswer(L"", true);
}

void AssistantEngine::RunOcrSnipAndCopy() {
    if (!overlay_) return;
    auto scr = std::make_shared<ScreenContextSnapshot>();
    if (!overlay_->CaptureScreenForAssistant(notifyHwnd_, *scr) || scr->jpegBytes.empty()) {
        if (cb_.showToast) cb_.showToast(scr->blockedPassword ? L"Blocked: password field" : L"Nothing captured");
        return;
    }
    std::wstring ocrTxt = TrimW(OcrFromJpegBytes(scr->jpegBytes));
    if (ocrTxt.empty()) {
        if (cb_.showToast) cb_.showToast(L"OCR found no readable text");
        return;
    }
    if (OpenClipboard(notifyHwnd_)) {
        EmptyClipboard();
        size_t bytes = (ocrTxt.size() + 1) * sizeof(wchar_t);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (g) {
            if (void* dst = GlobalLock(g)) {
                std::memcpy(dst, ocrTxt.data(), bytes);
                GlobalUnlock(g);
                SetClipboardData(CF_UNICODETEXT, g);
            } else GlobalFree(g);
        }
        CloseClipboard();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        lastPrompt_ = L"Offline OCR (" + scr->windowTitle + L")";
        lastReply_ = L"Copied OCR text:\n" + ocrTxt;
        copilot_.liveAnswer = L"[OCR Copied to Clipboard]\n" + ocrTxt;
    }
    PlayOutcomeChimeAsync(false);
    if (cb_.showToast) cb_.showToast(L"Copied " + std::to_wstring(ocrTxt.size()) + L" OCR chars");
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
