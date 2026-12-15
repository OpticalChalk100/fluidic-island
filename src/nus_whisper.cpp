#include "nus_whisper.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <shellapi.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace fs = std::filesystem;

namespace {

std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring NormKeyW(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        wchar_t lc = static_cast<wchar_t>(towlower(c));
        if ((lc >= L'a' && lc <= L'z') || (lc >= L'0' && lc <= L'9') || lc == L'\'') o.push_back(lc);
    }
    return o;
}

uint16_t PickFreeLoopbackPort() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0;
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    closesocket(s);
    return port;
}

std::string RandomHexTag(const char* prefix) {
    uint64_t a = GetTickCount64() ^ reinterpret_cast<uintptr_t>(&prefix);
    char buf[48];
    snprintf(buf, sizeof(buf), "%s%016llx", prefix, static_cast<unsigned long long>(a));
    return buf;
}

std::vector<uint8_t> BuildWav16k(const std::vector<int16_t>& pcm) {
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
    std::memcpy(wav.data(), "RIFF", 4); wr32(4, riffSz);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    wr32(16, 16); wr16(20, 1); wr16(22, 1); wr32(24, 16000); wr32(28, 32000); wr16(32, 2); wr16(34, 16);
    std::memcpy(wav.data() + 36, "data", 4); wr32(40, dataBytes);
    if (dataBytes > 0) std::memcpy(wav.data() + 44, pcm.data(), dataBytes);
    return wav;
}

bool ExtractJsonText(const std::string& json, std::string& out) {
    out.clear();
    size_t pos = json.find("\"text\"");
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + 6);
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) pos++;
    if (pos >= json.size() || json[pos] != '"') return false;
    pos++;
    bool esc = false;
    while (pos < json.size()) {
        char c = json[pos++];
        if (esc) {
            if (c == 'n') out.push_back(' ');
            else if (c == 't') out.push_back(' ');
            else out.push_back(c);
            esc = false;
        } else if (c == '\\') {
            esc = true;
        } else if (c == '"') {
            return true;
        } else {
            out.push_back(c);
        }
    }
    return false;
}

} // namespace

NusWhisper::NusWhisper() = default;

NusWhisper::~NusWhisper() {
    Shutdown();
}

void NusWhisper::Init() {
    shuttingDown_ = false;
    std::wstring base = GetDataDir();
    whisperDir_ = base + L"\\whisper";
    modelDir_ = base + L"\\whisper-models";
    CreateDirectoryW(whisperDir_.c_str(), nullptr);
    CreateDirectoryW(modelDir_.c_str(), nullptr);

    auto probe = [&]() {
        std::lock_guard<std::mutex> lk(mu_);
        cliPath_.clear();
        serverPath_.clear();
        modelPath_.clear();

        if (fs::exists(fs::path(whisperDir_ + L"\\whisper-cli.exe"))) cliPath_ = whisperDir_ + L"\\whisper-cli.exe";
        else if (fs::exists(fs::path(whisperDir_ + L"\\main.exe"))) cliPath_ = whisperDir_ + L"\\main.exe";
        if (fs::exists(fs::path(whisperDir_ + L"\\whisper-server.exe"))) serverPath_ = whisperDir_ + L"\\whisper-server.exe";

        static const wchar_t* kModels[] = {L"ggml-base.en-q5_1.bin", L"ggml-small.en-q5_1.bin"};
        for (const wchar_t* mn : kModels) {
            std::wstring p = modelDir_ + L"\\" + mn;
            if (fs::exists(fs::path(p))) { modelPath_ = p; break; }
        }
    };
    probe();
}

void NusWhisper::Shutdown() {
    shuttingDown_ = true;
    std::lock_guard<std::mutex> lk(mu_);
    StopServerLocked();
}

bool NusWhisper::IsAvailable() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !cliPath_.empty() && !modelPath_.empty();
}

std::wstring NusWhisper::StatusText() const {
    if (downloading_) return L"Whisper: Downloading...";
    if (IsAvailable()) return L"Whisper Local: Ready";
    return L"Whisper Local: Not Installed";
}

// Exact mirror of scripts/setup-voice.js URLs
void NusWhisper::EnsureInstalledAsync(std::function<void(const std::wstring&)> onProgress) {
    if (downloading_ || IsAvailable()) return;
    downloading_ = true;
    std::thread([this, onProgress]() {
        if (onProgress) onProgress(L"Downloading Whisper voice engine (b4938)...");
        std::wstring ps =
            L"$ProgressPreference='SilentlyContinue'; "
            L"$w='" + whisperDir_ + L"'; $m='" + modelDir_ + L"'; "
            L"New-Item -ItemType Directory -Force -Path $w,$m | Out-Null; "
            L"if (-not (Test-Path \"$w\\whisper-cli.exe\")) { "
            L"  $z=\"$w\\whisper-bin-x64.zip\"; "
            L"  Invoke-WebRequest -Uri 'https://github.com/ggml-org/whisper.cpp/releases/download/b4938/whisper-bin-x64.zip' -OutFile $z; "
            L"  Expand-Archive -LiteralPath $z -DestinationPath \"$w\\_u\" -Force; Remove-Item $z -Force; "
            L"  $c = Get-ChildItem \"$w\\_u\" -Recurse -Filter 'whisper-cli.exe' | Select-Object -First 1; "
            L"  if ($c) { Get-ChildItem $c.DirectoryName -File | Where-Object { $_.Name -match '^(whisper-cli\\.exe|whisper-server\\.exe|main\\.exe|.*\\.dll)$' } | ForEach-Object { Copy-Item $_.FullName \"$w\\$($_.Name)\" -Force } }; "
            L"  Remove-Item \"$w\\_u\" -Recurse -Force; "
            L"}; "
            L"if (-not (Test-Path \"$m\\ggml-base.en-q5_1.bin\")) { "
            L"  Invoke-WebRequest -Uri 'https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en-q5_1.bin' -OutFile \"$m\\ggml-base.en-q5_1.bin\"; "
            L"}";
        std::wstring args = L"-NoProfile -WindowStyle Hidden -Command \"" + ps + L"\"";
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"open";
        sei.lpFile = L"powershell.exe";
        sei.lpParameters = args.c_str();
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 180000);
            CloseHandle(sei.hProcess);
        }
        Init();
        downloading_ = false;
        if (onProgress) onProgress(IsAvailable() ? L"Whisper Local Ready!" : L"Whisper setup failed — check internet");
    }).detach();
}

void NusWhisper::WarmAsync() {
    if (!IsAvailable()) return;
    std::thread([this]() {
        std::lock_guard<std::mutex> lk(mu_);
        EnsureServerReadyLocked();
    }).detach();
}

int NusWhisper::AudioCtxForMs(double ms) {
    // Exact port of whisper-server.js audioCtxFor(ms)
    int need = static_cast<int>(std::ceil((ms / 1000.0) * 50.0)) + 48;
    int rounded = ((need + 63) / 64) * 64;
    return std::clamp(rounded, 256, 1500);
}

double NusWhisper::Rms16(const std::vector<int16_t>& pcm) {
    if (pcm.empty()) return 0.0;
    double sum = 0.0;
    for (int16_t s : pcm) sum += static_cast<double>(s) * s;
    return std::sqrt(sum / static_cast<double>(pcm.size()));
}

std::wstring NusWhisper::CollapseLoops(const std::wstring& text) {
    std::vector<std::wstring> w;
    std::wstringstream ss(text);
    std::wstring tok;
    while (ss >> tok) w.push_back(tok);

    std::vector<std::wstring> out;
    size_t i = 0;
    while (i < w.size()) {
        bool collapsed = false;
        for (size_t n = 1; n <= 12 && i + 3 * n <= w.size(); ++n) {
            size_t reps = 1;
            while (i + (reps + 1) * n <= w.size()) {
                bool match = true;
                for (size_t k = 0; k < n; ++k) {
                    if (NormKeyW(w[i + k]) != NormKeyW(w[i + reps * n + k])) { match = false; break; }
                }
                if (!match) break;
                reps++;
            }
            if (reps >= 3) {
                for (size_t k = 0; k < n; ++k) out.push_back(w[i + k]);
                i += reps * n;
                collapsed = true;
                break;
            }
        }
        if (!collapsed) out.push_back(w[i++]);
    }
    std::wstring joined;
    for (size_t k = 0; k < out.size(); ++k) {
        if (k) joined += L' ';
        joined += out[k];
    }
    return joined;
}

std::wstring NusWhisper::DropRepeatedSentences(const std::wstring& text) {
    std::vector<std::wstring> parts;
    std::wstring cur;
    for (wchar_t c : text) {
        cur.push_back(c);
        if (c == L'.' || c == L'!' || c == L'?') {
            auto t = TrimW(cur);
            if (!t.empty()) parts.push_back(t);
            cur.clear();
        }
    }
    auto rem = TrimW(cur);
    if (!rem.empty()) parts.push_back(rem);

    std::vector<std::wstring> out;
    for (const auto& p : parts) {
        if (!out.empty() && NormKeyW(p) == NormKeyW(out.back()) && !NormKeyW(p).empty()) continue;
        out.push_back(p);
    }
    std::wstring joined;
    for (size_t k = 0; k < out.size(); ++k) {
        if (k) joined += L' ';
        joined += out[k];
    }
    return joined;
}

bool NusWhisper::Plausible(const std::wstring& text, double audioMs) {
    size_t words = 0;
    std::wstringstream ss(text);
    std::wstring tok;
    while (ss >> tok) words++;
    size_t cap = static_cast<size_t>(std::ceil((audioMs / 1000.0) * 5.0)) + 3;
    return words <= cap;
}

std::wstring NusWhisper::CleanTranscript(const std::wstring& raw, double audioMs) {
    // Strip [...] and (...) whisper annotations like [BLANK_AUDIO] / (music)
    std::wstring s;
    int depthSq = 0, depthPr = 0;
    for (wchar_t c : raw) {
        if (c == L'[') { depthSq++; continue; }
        if (c == L']') { if (depthSq > 0) depthSq--; continue; }
        if (c == L'(') { depthPr++; continue; }
        if (c == L')') { if (depthPr > 0) depthPr--; continue; }
        if (depthSq == 0 && depthPr == 0) {
            if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
            s.push_back(c);
        }
    }
    // Collapse multiple spaces
    std::wstring collapsed;
    bool prevSp = true;
    for (wchar_t c : s) {
        if (c == L' ') {
            if (!prevSp) collapsed.push_back(L' ');
            prevSp = true;
        } else {
            collapsed.push_back(c);
            prevSp = false;
        }
    }
    collapsed = TrimW(collapsed);
    collapsed = DropRepeatedSentences(CollapseLoops(collapsed));
    int alnumCnt = 0;
    for (wchar_t c : collapsed) if (iswalnum(c)) alnumCnt++;
    if (alnumCnt < 2) return {};
    if (audioMs > 0.0 && !Plausible(collapsed, audioMs)) return {};
    return (collapsed.size() > 1) ? collapsed : std::wstring{};
}

void NusWhisper::StopServerLocked() {
    if (serverProc_) {
        TerminateProcess(serverProc_, 0);
        CloseHandle(serverProc_);
        serverProc_ = nullptr;
    }
    serverPort_ = 0;
}

bool NusWhisper::EnsureServerReadyLocked() {
    if (shuttingDown_ || serverPath_.empty() || modelPath_.empty()) return false;
    if (serverProc_) {
        DWORD code = 0;
        if (GetExitCodeProcess(serverProc_, &code) && code == STILL_ACTIVE) return true;
        CloseHandle(serverProc_);
        serverProc_ = nullptr;
        serverPort_ = 0;
    }

    uint16_t port = PickFreeLoopbackPort();
    if (port == 0) return false;
    prefix_ = RandomHexTag("/p");
    route_ = RandomHexTag("/i");

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    DWORD threads = std::clamp<DWORD>(si.dwNumberOfProcessors, 2, 8);

    std::wstring cmd = L"\"" + serverPath_ + L"\" -m \"" + modelPath_ + L"\" -t " + std::to_wstring(threads) +
        L" -l en -nf -bo 1 -bs 1 -nt --host 127.0.0.1 --port " + std::to_wstring(port) +
        L" --request-path " + Utf8ToWide(prefix_) + L" --inference-path " + Utf8ToWide(route_);

    STARTUPINFOW sti{};
    sti.cb = sizeof(sti);
    sti.dwFlags = STARTF_USESHOWWINDOW;
    sti.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        whisperDir_.c_str(), &sti, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    serverProc_ = pi.hProcess;
    serverPort_ = port;

    // Wait up to 6s for /health
    DWORD t0 = GetTickCount();
    std::wstring healthPath = Utf8ToWide(prefix_ + "/health");
    bool ready = false;
    while (!shuttingDown_ && (GetTickCount() - t0) < 6000) {
        DWORD ec = 0;
        if (GetExitCodeProcess(serverProc_, &ec) && ec != STILL_ACTIVE) break;
        HINTERNET hS = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        if (hS) {
            WinHttpSetTimeouts(hS, 500, 500, 500, 500);
            HINTERNET hC = WinHttpConnect(hS, L"127.0.0.1", port, 0);
            if (hC) {
                HINTERNET hR = WinHttpOpenRequest(hC, L"GET", healthPath.c_str(), nullptr, nullptr, nullptr, 0);
                if (hR && WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(hR, nullptr)) {
                    DWORD st = 0, sz = sizeof(st);
                    WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &st, &sz, nullptr);
                    if (st == 200) ready = true;
                }
                if (hR) WinHttpCloseHandle(hR);
                WinHttpCloseHandle(hC);
            }
            WinHttpCloseHandle(hS);
        }
        if (ready) break;
        Sleep(80);
    }
    if (!ready) StopServerLocked();
    return ready;
}

bool NusWhisper::HttpTranscribeServer(const std::vector<uint8_t>& wav, int audioCtx, bool careful, std::string& outJson) {
    outJson.clear();
    uint16_t port = 0;
    std::string fullRoute;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!EnsureServerReadyLocked()) return false;
        port = serverPort_;
        fullRoute = prefix_ + route_;
    }

    std::string boundary = RandomHexTag("----fiw");
    std::string body;
    auto addField = [&](const char* k, const std::string& v) {
        body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + k + "\"\r\n\r\n" + v + "\r\n";
    };
    addField("response_format", "json");
    addField("language", "en");
    if (careful) {
        addField("beam_size", "5");
        addField("temperature_inc", "0");
    } else {
        addField("temperature_inc", "0");
        addField("best_of", "1");
        addField("no_timestamps", "true");
        addField("audio_ctx", std::to_string(audioCtx));
    }
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wav.data()), wav.size());
    body += "\r\n--" + boundary + "--\r\n";

    HINTERNET hS = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    if (!hS) return false;
    WinHttpSetTimeouts(hS, 1500, 1500, 6000, 8000);
    HINTERNET hC = WinHttpConnect(hS, L"127.0.0.1", port, 0);
    bool ok = false;
    if (hC) {
        std::wstring pathW = Utf8ToWide(fullRoute);
        HINTERNET hR = WinHttpOpenRequest(hC, L"POST", pathW.c_str(), nullptr, nullptr, nullptr, 0);
        if (hR) {
            std::wstring hdr = L"Content-Type: multipart/form-data; boundary=" + Utf8ToWide(boundary) + L"\r\n";
            if (WinHttpSendRequest(hR, hdr.c_str(), static_cast<DWORD>(hdr.size()),
                                   const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0) &&
                WinHttpReceiveResponse(hR, nullptr)) {
                DWORD st = 0, sz = sizeof(st);
                WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &st, &sz, nullptr);
                if (st == 200) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hR, &avail) && avail > 0) {
                        std::string ch(avail, '\0');
                        DWORD rd = 0;
                        if (WinHttpReadData(hR, ch.data(), avail, &rd) && rd > 0) outJson.append(ch.data(), rd);
                        else break;
                    }
                    ok = !outJson.empty();
                }
            }
            WinHttpCloseHandle(hR);
        }
        WinHttpCloseHandle(hC);
    }
    WinHttpCloseHandle(hS);
    return ok;
}

bool NusWhisper::RunCliTranscribe(const std::vector<uint8_t>& wav, double audioMs, std::string& outStdout) {
    outStdout.clear();
    std::wstring cli, mdl, wdir;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cli = cliPath_; mdl = modelPath_; wdir = whisperDir_;
    }
    if (cli.empty() || mdl.empty()) return false;

    wchar_t tmpDir[MAX_PATH]{}, tmpWav[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    swprintf_s(tmpWav, L"%sfi_w_%llu.wav", tmpDir, GetTickCount64());
    {
        std::ofstream wf(fs::path(tmpWav), std::ios::binary | std::ios::trunc);
        if (!wf) return false;
        wf.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    DWORD threads = std::clamp<DWORD>(si.dwNumberOfProcessors, 2, 8);
    std::wstring cmd = L"\"" + cli + L"\" -m \"" + mdl + L"\" -f \"" + tmpWav + L"\" -l en -t " + std::to_wstring(threads);
    if (audioMs < 25000.0) {
        cmd += L" -ac " + std::to_wstring(AudioCtxForMs(audioMs)) + L" -nf -bo 1 -bs 1";
    }
    cmd += L" -nt -np";

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) { DeleteFileW(tmpWav); return false; }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW sti{};
    sti.cb = sizeof(sti);
    sti.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    sti.wShowWindow = SW_HIDE;
    sti.hStdOutput = hWrite;
    sti.hStdError = nullptr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    BOOL started = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wdir.c_str(), &sti, &pi);
    CloseHandle(hWrite);
    if (started) {
        CloseHandle(pi.hThread);
        char buf[4096];
        DWORD rd = 0;
        while (ReadFile(hRead, buf, sizeof(buf), &rd, nullptr) && rd > 0) {
            outStdout.append(buf, rd);
        }
        WaitForSingleObject(pi.hProcess, 15000);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(hRead);
    DeleteFileW(tmpWav);
    return !outStdout.empty();
}

bool NusWhisper::TranscribePcm16(const std::vector<int16_t>& pcm, bool carefulMode, std::wstring& outText, std::wstring& outErr) {
    outText.clear();
    outErr.clear();
    if (!IsAvailable()) {
        outErr = L"whisper_not_installed";
        return false;
    }
    double audioMs = static_cast<double>(pcm.size()) / 16.0;
    if (audioMs < 350.0) {
        outErr = L"too_short";
        return false;
    }
    if (Rms16(pcm) < 20.0) {
        outErr = L"too_quiet";
        return false;
    }

    auto wav = BuildWav16k(pcm);
    int ctx = AudioCtxForMs(audioMs);
    std::string raw8;
    std::string json;
    if (HttpTranscribeServer(wav, ctx, carefulMode, json)) {
        ExtractJsonText(json, raw8);
    }
    if (raw8.empty()) {
        RunCliTranscribe(wav, audioMs, raw8);
    }

    outText = CleanTranscript(Utf8ToWide(raw8), audioMs);
    return !outText.empty();
}
