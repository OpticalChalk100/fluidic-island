#include "assistant_engine.hpp"
#include <wincrypt.h>
#include <winhttp.h>
#include <sapi.h>
#include <shlobj.h>
#include <shellapi.h>
#include <fstream>
#include <sstream>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace fs = std::filesystem;

namespace {

// Explicit SAPI GUIDs so MinGW links cleanly without extra SDK import libs
const CLSID kClsidSpVoice        = {0x96749377, 0x3391, 0x11D2, {0x9E, 0xE3, 0x00, 0xC0, 0x4F, 0x79, 0x73, 0x96}};
const IID   kIidISpVoice         = {0x6C44DF74, 0x72B9, 0x4992, {0xA1, 0xEC, 0xEF, 0x99, 0x6E, 0x04, 0x22, 0xD4}};
const CLSID kClsidInprocReco     = {0x41B89B6B, 0x9399, 0x11D2, {0x96, 0x23, 0x00, 0xC0, 0x4F, 0x8E, 0xE6, 0x28}};
const IID   kIidISpRecognizer    = {0xC2B5F241, 0xDAA0, 0x4507, {0x9E, 0x16, 0x5A, 0x1E, 0xAA, 0x2B, 0x7A, 0x5C}};
const CLSID kClsidSpStream       = {0x715D9C59, 0x4442, 0x11D2, {0x96, 0x05, 0x00, 0xC0, 0x4F, 0x8E, 0xE6, 0x28}};
const IID   kIidISpStream        = {0x12E3CCA9, 0x7518, 0x44C5, {0xA5, 0xE7, 0xBA, 0x5A, 0x79, 0xCB, 0x92, 0x9E}};
const GUID  kSpdfIdWaveFormatEx  = {0xC31ADBAE, 0x527F, 0x4FF5, {0xA2, 0x30, 0xF6, 0x2B, 0xB6, 0x1F, 0xF7, 0x0C}};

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

bool SapiTranscribeWavOffline(const std::vector<uint8_t>& wavBytes, std::wstring& outText) {
    outText.clear();
    if (wavBytes.size() <= 44) return false;

    wchar_t tmpDir[MAX_PATH]{}, tmpWav[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    swprintf_s(tmpWav, L"%sfi_stt_%llu.wav", tmpDir, GetTickCount64());
    {
        std::ofstream wf(fs::path(tmpWav), std::ios::binary | std::ios::trunc);
        if (!wf) return false;
        wf.write(reinterpret_cast<const char*>(wavBytes.data()), static_cast<std::streamsize>(wavBytes.size()));
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    {
        ComPtr<ISpRecognizer> rec;
        ComPtr<ISpStream> stm;
        ComPtr<ISpRecoContext> ctx;
        ComPtr<ISpRecoGrammar> gram;
        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = 16000;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = 32000;

        if (SUCCEEDED(CoCreateInstance(kClsidInprocReco, nullptr, CLSCTX_ALL, kIidISpRecognizer, reinterpret_cast<void**>(rec.Put()))) && rec &&
            SUCCEEDED(CoCreateInstance(kClsidSpStream, nullptr, CLSCTX_ALL, kIidISpStream, reinterpret_cast<void**>(stm.Put()))) && stm &&
            SUCCEEDED(stm->BindToFile(tmpWav, SPFM_OPEN_READONLY, nullptr, nullptr, 0)) &&
            SUCCEEDED(rec->SetInput(stm.Get(), TRUE)) &&
            SUCCEEDED(rec->CreateRecoContext(ctx.Put())) && ctx &&
            SUCCEEDED(ctx->SetInterest(SPFEI(SPEI_RECOGNITION) | SPFEI(SPEI_HYPOTHESIS) | SPFEI(SPEI_END_SR_STREAM),
                                       SPFEI(SPEI_RECOGNITION) | SPFEI(SPEI_HYPOTHESIS) | SPFEI(SPEI_END_SR_STREAM))) &&
            SUCCEEDED(ctx->CreateGrammar(1, gram.Put())) && gram &&
            SUCCEEDED(gram->LoadDictation(nullptr, SPLO_STATIC)) &&
            SUCCEEDED(gram->SetDictationState(SPRS_ACTIVE))) {

            std::wstring combined, lastHyp;
            DWORD startMs = GetTickCount();
            bool done = false;
            while (!done && (GetTickCount() - startMs) < 6000) {
                ctx->WaitForNotifyEvent(800);
                SPEVENT ev{};
                ULONG fetched = 0;
                while (ctx->GetEvents(1, &ev, &fetched) == S_OK && fetched > 0) {
                    if (ev.eEventId == SPEI_RECOGNITION && ev.lParam) {
                        ISpRecoResult* res = reinterpret_cast<ISpRecoResult*>(ev.lParam);
                        LPWSTR txt = nullptr;
                        if (SUCCEEDED(res->GetText(SP_GETWHOLEPHRASE, SP_GETWHOLEPHRASE, TRUE, &txt, nullptr)) && txt) {
                            if (!combined.empty()) combined += L" ";
                            combined += txt;
                            CoTaskMemFree(txt);
                        }
                    } else if (ev.eEventId == SPEI_HYPOTHESIS && ev.lParam) {
                        ISpRecoResult* res = reinterpret_cast<ISpRecoResult*>(ev.lParam);
                        LPWSTR txt = nullptr;
                        if (SUCCEEDED(res->GetText(SP_GETWHOLEPHRASE, SP_GETWHOLEPHRASE, TRUE, &txt, nullptr)) && txt) {
                            lastHyp = txt;
                            CoTaskMemFree(txt);
                        }
                    } else if (ev.eEventId == SPEI_END_SR_STREAM) {
                        done = true;
                    }
                    if ((ev.elParamType == SPET_LPARAM_IS_OBJECT || ev.elParamType == SPET_LPARAM_IS_POINTER) && ev.lParam) {
                        if (ev.elParamType == SPET_LPARAM_IS_OBJECT) reinterpret_cast<IUnknown*>(ev.lParam)->Release();
                        else CoTaskMemFree(reinterpret_cast<void*>(ev.lParam));
                    }
                }
            }
            if (combined.empty() && !lastHyp.empty()) combined = lastHyp;
            outText = TrimW(combined);
            ok = !outText.empty();
            gram->SetDictationState(SPRS_INACTIVE);
            stm->Close();
        }
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
    DeleteFileW(tmpWav);
    return ok;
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

void OpenKnownFolder(REFKNOWNFOLDERID fid) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
        ShellExecuteW(nullptr, L"open", p, nullptr, nullptr, SW_SHOWNORMAL);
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
}

void AssistantEngine::Shutdown() {
    shuttingDown_ = true;
    StopAudioCaptureAndRun(true);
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
        ShellExecuteW(nullptr, L"open", L"https://www.youtube.com", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened YouTube";
        return true;
    }
    if (contains(L"open gmail") || contains(L"check gmail")) {
        ShellExecuteW(nullptr, L"open", L"https://mail.google.com", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Gmail";
        return true;
    }
    if (contains(L"open notepad") || lc == L"notepad") {
        ShellExecuteW(nullptr, L"open", L"notepad.exe", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Notepad";
        return true;
    }
    if (contains(L"calculator") || lc == L"calc") {
        ShellExecuteW(nullptr, L"open", L"calc.exe", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Calculator";
        return true;
    }
    if (contains(L"open settings") || contains(L"windows settings")) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Windows Settings";
        return true;
    }
    if (contains(L"open browser") || contains(L"open chrome") || contains(L"open brave")) {
        ShellExecuteW(nullptr, L"open", L"https://www.google.com", nullptr, nullptr, SW_SHOWNORMAL);
        outOutcome = L"Opened Browser";
        return true;
    }
    if (lc.rfind(L"search ", 0) == 0 || lc.rfind(L"google ", 0) == 0) {
        size_t sp = input.find(L' ');
        std::wstring q = (sp != std::wstring::npos) ? TrimW(input.substr(sp + 1)) : L"";
        if (!q.empty()) {
            ShellExecuteW(nullptr, L"open", (L"https://www.google.com/search?q=" + UrlEncodeW(q)).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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
    return false;
}

// --- WaveIn Audio Capture (16kHz Mono PCM via CALLBACK_EVENT, zero callback deadlock) ---
void AssistantEngine::WaveCaptureLoop(HANDLE ev, HWAVEIN hwi) {
    while (!shuttingDown_) {
        WaitForSingleObject(ev, 80);
        bool keep = false;
        {
            std::lock_guard<std::mutex> lk(audioMu_);
            keep = capturing_;
            for (int i = 0; i < 4; ++i) {
                if (waveHeaders_[i].size() < sizeof(WAVEHDR)) continue;
                auto* hdr = reinterpret_cast<WAVEHDR*>(waveHeaders_[i].data());
                if (!(hdr->dwFlags & WHDR_DONE)) continue;
                if (hdr->dwBytesRecorded > 0) {
                    const int16_t* s = reinterpret_cast<const int16_t*>(hdr->lpData);
                    size_t count = hdr->dwBytesRecorded / sizeof(int16_t);
                    pcmSamples_.insert(pcmSamples_.end(), s, s + count);
                    double sumSq = 0.0;
                    for (size_t j = 0; j < count; ++j) sumSq += static_cast<double>(s[j]) * s[j];
                    float rms = static_cast<float>(std::sqrt(sumSq / std::max<size_t>(1, count)) / 2400.0);
                    voiceLevel_ = std::clamp(rms, 0.05f, 1.0f);
                }
                if (keep && !shuttingDown_) {
                    hdr->dwBytesRecorded = 0;
                    waveInAddBuffer(hwi, hdr, sizeof(WAVEHDR));
                }
            }
        }
        if (!keep) break;
    }
}

bool AssistantEngine::StartWaveCapture(AssistantEngine* self) {
    if (waveInGetNumDevs() == 0) return false;
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = 16000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 2;
    wfx.nAvgBytesPerSec = 32000;

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return false;
    HWAVEIN hwi = nullptr;
    if (waveInOpen(&hwi, WAVE_MAPPER, &wfx, reinterpret_cast<DWORD_PTR>(ev),
                   0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(ev);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(self->audioMu_);
        self->pcmSamples_.clear();
        self->waveIn_ = hwi;
        self->waveEv_ = ev;
        self->capturing_ = true;
        for (int i = 0; i < 4; ++i) {
            self->waveBufs_[i].assign(1280, 0); // 80ms chunks
            self->waveHeaders_[i].assign(sizeof(WAVEHDR), 0);
            auto* hdr = reinterpret_cast<WAVEHDR*>(self->waveHeaders_[i].data());
            hdr->lpData = reinterpret_cast<LPSTR>(self->waveBufs_[i].data());
            hdr->dwBufferLength = static_cast<DWORD>(self->waveBufs_[i].size() * sizeof(int16_t));
            waveInPrepareHeader(hwi, hdr, sizeof(WAVEHDR));
            waveInAddBuffer(hwi, hdr, sizeof(WAVEHDR));
        }
    }
    waveInStart(hwi);
    self->waveThread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        auto* s = static_cast<AssistantEngine*>(p);
        s->WaveCaptureLoop(s->waveEv_, reinterpret_cast<HWAVEIN>(s->waveIn_));
        return 0;
    }, self, 0, nullptr);
    return true;
}

void AssistantEngine::StopAudioCaptureAndRun(bool cancel) {
    HWAVEIN hwi = nullptr;
    HANDLE ev = nullptr;
    HANDLE th = nullptr;
    bool dictMode = false;
    std::vector<int16_t> samples;
    {
        std::lock_guard<std::mutex> lk(audioMu_);
        if (!capturing_) return;
        capturing_ = false;
        hwi = reinterpret_cast<HWAVEIN>(waveIn_);
        ev = waveEv_;
        th = waveThread_;
        waveIn_ = nullptr;
        waveEv_ = nullptr;
        waveThread_ = nullptr;
        dictMode = captureDictation_;
    }
    if (ev) SetEvent(ev);
    if (th) {
        WaitForSingleObject(th, 1500);
        CloseHandle(th);
    }
    if (hwi) {
        waveInStop(hwi);
        waveInReset(hwi);
        for (int i = 0; i < 4; ++i) {
            if (waveHeaders_[i].size() >= sizeof(WAVEHDR)) {
                auto* hdr = reinterpret_cast<WAVEHDR*>(waveHeaders_[i].data());
                if (hdr->dwBytesRecorded > 0) {
                    std::lock_guard<std::mutex> lk(audioMu_);
                    const int16_t* s = reinterpret_cast<const int16_t*>(hdr->lpData);
                    pcmSamples_.insert(pcmSamples_.end(), s, s + (hdr->dwBytesRecorded / sizeof(int16_t)));
                }
                waveInUnprepareHeader(hwi, hdr, sizeof(WAVEHDR));
            }
        }
        waveInClose(hwi);
    }
    if (ev) CloseHandle(ev);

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

    // Gentle auto-gain boost so quiet laptop mic arrays trigger SAPI cleanly
    int16_t peak = 0;
    for (int16_t v : samples) {
        int16_t av = (v < 0) ? (v == -32768 ? 32767 : -v) : v;
        if (av > peak) peak = av;
    }
    if (peak > 120 && peak < 12000) {
        float gain = std::min(10.0f, 18000.0f / static_cast<float>(peak));
        for (auto& v : samples) {
            int32_t scaled = static_cast<int32_t>(std::lround(v * gain));
            v = static_cast<int16_t>(std::clamp(scaled, -32767, 32767));
        }
    }

    // Append 250ms trailing silence so SAPI finishes the last word cleanly
    samples.insert(samples.end(), 4000, 0);

    auto wav = BuildWavFromPcm16(samples, 16000);
    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_ = AssistantPhase::Thinking;
        lastAction_ = dictMode ? L"Transcribing dictation..." : L"Listening finished...";
    }
    NotifyChanged();

    std::thread([this, w = std::move(wav), dictMode]() mutable {
        HandleAudioFinished(std::move(w), dictMode);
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

void AssistantEngine::HandleAudioFinished(std::vector<uint8_t> wavBytes, bool dictationMode) {
    if (dictationMode) {
        std::wstring transcript;
        AiProvider prv;
        std::wstring key;
        { std::lock_guard<std::mutex> lk(mu_); prv = provider_; key = apiKey_; }

        bool ok = false;
        if (prv == AiProvider::OpenAI && !key.empty()) {
            std::string t8;
            ok = HttpPostMultipartAudioOpenAI(key, wavBytes, t8);
            transcript = TrimW(Utf8ToWide(t8));
        } else if (prv == AiProvider::Gemini && !key.empty()) {
            ok = CallAiTextOrVision(L"You are a verbatim speech-to-text transcriber. Output ONLY the exact spoken words cleanly punctuated, with no commentary or quotes.",
                                    L"Transcribe the audio.", nullptr, nullptr, &wavBytes, "audio/wav", transcript);
            transcript = TrimW(transcript);
        }
        if (!ok || transcript.empty()) {
            ok = SapiTranscribeWavOffline(wavBytes, transcript);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            phase_ = AssistantPhase::Idle;
            if (ok && !transcript.empty()) {
                lastPrompt_ = L"[Dictated]";
                lastReply_ = transcript;
            }
        }
        if (ok && !transcript.empty()) {
            if (PasteDictationText(transcript)) {
                if (cb_.showToast) cb_.showToast(L"Pasted dictation");
            } else {
                if (cb_.showToast) cb_.showToast(L"Dictation ready (focus text box)");
            }
        } else {
            if (cb_.showToast) cb_.showToast(L"No speech heard");
        }
        NotifyChanged();
        return;
    }

    // Voice Ask or Coach turn
    std::wstring transcript;
    AiProvider prv;
    std::wstring key;
    { std::lock_guard<std::mutex> lk(mu_); prv = provider_; key = apiKey_; }
    if (prv == AiProvider::OpenAI && !key.empty()) {
        std::string t8;
        if (HttpPostMultipartAudioOpenAI(key, wavBytes, t8)) transcript = TrimW(Utf8ToWide(t8));
    } else if (prv == AiProvider::Gemini && !key.empty()) {
        std::wstring combined;
        if (CallAiTextOrVision(L"First line: TRANSCRIPT|<exact words spoken>. Second line onward: concise helpful answer (max 2 sentences). If Speaking Practice is active, reply: STRENGTH|<1 thing done well>\\nTIP|<1 short next-try tip>.",
                               coach_.active ? L"Speaking coach turn." : L"Respond to spoken request.",
                               nullptr, nullptr, &wavBytes, "audio/wav", combined)) {
            size_t nl = combined.find(L'\n');
            std::wstring first = (nl != std::wstring::npos) ? combined.substr(0, nl) : combined;
            if (first.rfind(L"TRANSCRIPT|", 0) == 0) {
                transcript = TrimW(first.substr(11));
                std::wstring rest = (nl != std::wstring::npos) ? TrimW(combined.substr(nl + 1)) : L"";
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
                if (!rest.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        phase_ = AssistantPhase::Idle;
                        lastPrompt_ = transcript;
                        lastReply_ = rest;
                        if (coach_.active) {
                            size_t sp = rest.find(L"STRENGTH|");
                            size_t tp = rest.find(L"TIP|");
                            if (sp != std::wstring::npos) coach_.lastStrength = rest.substr(sp + 9, (tp != std::wstring::npos && tp > sp) ? tp - sp - 9 : 80);
                            if (tp != std::wstring::npos) coach_.lastTip = rest.substr(tp + 4);
                        }
                        if (vault_) vault_->AppendDiary(transcript, rest);
                        if (voiceReply_) SpeakTextAsync(rest);
                    }
                    NotifyChanged();
                    return;
                }
            } else {
                transcript = combined;
            }
        }
    }

    if (transcript.empty()) {
        SapiTranscribeWavOffline(wavBytes, transcript);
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
        lastReply_ = key.empty()
            ? L"No speech heard offline. Try speaking clearly (e.g. 'open downloads'), or paste an API key in AI -> Setup & Keys."
            : L"Voice request failed — check your internet connection or API key in AI -> Setup & Keys.";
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
