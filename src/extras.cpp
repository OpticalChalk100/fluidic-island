#include <winsock2.h>
#include <ws2tcpip.h>
#include "extras.hpp"
#include <winhttp.h>
#include <wbemidl.h>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

// --- Brightness helpers (WMI for laptop panels + DXVA2 fallback for external monitors) ---

bool WmiGetBrightness(int& outPct) {
    ComPtr<IWbemLocator> loc;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(loc.Put()))))
        return false;
    ComPtr<IWbemServices> svc;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.Put());
    SysFreeString(ns);
    if (FAILED(hr) || !svc) return false;
    CoSetProxyBlanket(svc.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

    ComPtr<IEnumWbemClassObject> en;
    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
    hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, en.Put());
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !en) return false;

    ComPtr<IWbemClassObject> obj;
    ULONG ret = 0;
    if (SUCCEEDED(en->Next(1000, 1, obj.Put(), &ret)) && ret > 0 && obj) {
        VARIANT vt{};
        VariantInit(&vt);
        if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vt, nullptr, nullptr))) {
            outPct = (vt.vt == VT_UI1) ? vt.bVal : vt.lVal;
            VariantClear(&vt);
            return true;
        }
        VariantClear(&vt);
    }
    return false;
}

bool WmiSetBrightness(int pct) {
    pct = std::clamp(pct, 0, 100);
    ComPtr<IWbemLocator> loc;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(loc.Put()))))
        return false;
    ComPtr<IWbemServices> svc;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.Put());
    SysFreeString(ns);
    if (FAILED(hr) || !svc) return false;
    CoSetProxyBlanket(svc.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

    ComPtr<IEnumWbemClassObject> en;
    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM WmiMonitorBrightnessMethods");
    hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, en.Put());
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !en) return false;

    ComPtr<IWbemClassObject> inst;
    ULONG ret = 0;
    if (FAILED(en->Next(1000, 1, inst.Put(), &ret)) || ret == 0 || !inst) return false;

    VARIANT pathVar{};
    VariantInit(&pathVar);
    if (FAILED(inst->Get(L"__PATH", 0, &pathVar, nullptr, nullptr)) || pathVar.vt != VT_BSTR) {
        VariantClear(&pathVar);
        return false;
    }

    ComPtr<IWbemClassObject> cls;
    BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
    hr = svc->GetObject(clsName, 0, nullptr, cls.Put(), nullptr);
    SysFreeString(clsName);
    if (FAILED(hr) || !cls) { VariantClear(&pathVar); return false; }

    ComPtr<IWbemClassObject> inSig, inParams;
    BSTR methName = SysAllocString(L"WmiSetBrightness");
    if (SUCCEEDED(cls->GetMethod(methName, 0, inSig.Put(), nullptr)) && inSig &&
        SUCCEEDED(inSig->SpawnInstance(0, inParams.Put())) && inParams) {
        VARIANT vTimeout{};
        vTimeout.vt = VT_I4;
        vTimeout.lVal = 0;
        inParams->Put(L"Timeout", 0, &vTimeout, 0);

        VARIANT vBright{};
        vBright.vt = VT_UI1;
        vBright.bVal = static_cast<BYTE>(pct);
        inParams->Put(L"Brightness", 0, &vBright, 0);

        ComPtr<IWbemClassObject> outParams;
        hr = svc->ExecMethod(pathVar.bstrVal, methName, 0, nullptr, inParams.Get(), outParams.Put(), nullptr);
        SysFreeString(methName);
        VariantClear(&pathVar);
        return SUCCEEDED(hr);
    }
    SysFreeString(methName);
    VariantClear(&pathVar);
    return false;
}

bool DxvaGetBrightness(HMONITOR mon, int& outPct) {
    if (!mon) return false;
    DWORD n = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(mon, &n) || n == 0) return false;
    std::vector<PHYSICAL_MONITOR> pms(n);
    if (!GetPhysicalMonitorsFromHMONITOR(mon, n, pms.data())) return false;
    DWORD mn = 0, cur = 0, mx = 100;
    bool ok = false;
    if (GetMonitorBrightness(pms[0].hPhysicalMonitor, &mn, &cur, &mx) && mx > mn) {
        outPct = static_cast<int>(std::round((cur - mn) * 100.0 / (mx - mn)));
        ok = true;
    }
    DestroyPhysicalMonitors(n, pms.data());
    return ok;
}

bool DxvaSetBrightness(HMONITOR mon, int pct) {
    if (!mon) return false;
    DWORD n = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(mon, &n) || n == 0) return false;
    std::vector<PHYSICAL_MONITOR> pms(n);
    if (!GetPhysicalMonitorsFromHMONITOR(mon, n, pms.data())) return false;
    bool ok = false;
    for (DWORD i = 0; i < n; i++) {
        DWORD mn = 0, cur = 0, mx = 100;
        if (GetMonitorBrightness(pms[i].hPhysicalMonitor, &mn, &cur, &mx) && mx > mn) {
            DWORD val = mn + static_cast<DWORD>(std::round((mx - mn) * (std::clamp(pct, 0, 100) / 100.0)));
            if (SetMonitorBrightness(pms[i].hPhysicalMonitor, val)) ok = true;
        }
    }
    DestroyPhysicalMonitors(n, pms.data());
    return ok;
}

// --- WinHTTP & JSON string helpers for LRCLIB ---

std::wstring UrlEnc(const std::wstring& w) {
    std::string u = WideToUtf8(w);
    std::wstring out;
    for (unsigned char c : u) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out += static_cast<wchar_t>(c);
        } else if (c == ' ') {
            out += L"%20";
        } else {
            wchar_t b[8];
            swprintf_s(b, L"%%%02X", c);
            out += b;
        }
    }
    return out;
}

std::string ExtractJsonStrField(const std::string& json, const char* key) {
    std::string pat = std::string("\"") + key + "\":";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return {};
    pos += pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    if (pos >= json.size() || json[pos] != '"') return {};
    pos++;
    std::string out;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') break;
        if (c == '\\' && pos < json.size()) {
            char e = json[pos++];
            if (e == 'n') out += '\n';
            else if (e == 'r') out += '\r';
            else if (e == 't') out += '\t';
            else if (e == '"' || e == '\\' || e == '/') out += e;
            else if (e == 'u' && pos + 4 <= json.size()) {
                unsigned int cp = 0;
                if (sscanf_s(json.substr(pos, 4).c_str(), "%x", &cp) == 1 && cp < 0x80) {
                    out += static_cast<char>(cp);
                }
                pos += 4;
            }
        } else {
            out += c;
        }
    }
    return out;
}

std::vector<LyricLine> ParseLrc(const std::string& lrc, bool synced) {
    std::vector<LyricLine> lines;
    std::istringstream iss(lrc);
    std::string raw;
    while (std::getline(iss, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        if (raw.empty()) continue;
        if (!synced) {
            lines.push_back({-1.0, Utf8ToWide(raw)});
            continue;
        }
        // Parse [mm:ss.xx] or [mm:ss.xxx]
        size_t p = 0;
        double ts = -1.0;
        while (p < raw.size() && raw[p] == '[') {
            size_t close = raw.find(']', p);
            if (close == std::string::npos) break;
            std::string tag = raw.substr(p + 1, close - p - 1);
            int mm = 0;
            double ss = 0.0;
            if (sscanf_s(tag.c_str(), "%d:%lf", &mm, &ss) == 2) {
                ts = mm * 60.0 + ss;
            }
            p = close + 1;
        }
        while (p < raw.size() && raw[p] == ' ') p++;
        if (ts >= 0.0 && p < raw.size()) {
            lines.push_back({ts, Utf8ToWide(raw.substr(p))});
        }
    }
    if (synced) {
        std::sort(lines.begin(), lines.end(), [](const LyricLine& a, const LyricLine& b) {
            return a.timeSec < b.timeSec;
        });
    }
    return lines;
}

// --- Pure C++20 QR Code Encoder (Versions 1..4, Byte Mode, EC Level L) ---

uint8_t GfMul(uint8_t x, uint8_t y) {
    int r = 0;
    for (int i = 7; i >= 0; i--) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        if ((y >> i) & 1) r ^= x;
    }
    return static_cast<uint8_t>(r);
}

std::vector<uint8_t> RsCompute(const std::vector<uint8_t>& data, int ecLen) {
    std::vector<uint8_t> gen(ecLen, 0);
    gen[ecLen - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < ecLen; i++) {
        for (int j = 0; j < ecLen; j++) {
            gen[j] = GfMul(gen[j], root);
            if (j + 1 < ecLen) gen[j] ^= gen[j + 1];
        }
        root = GfMul(root, 0x02);
    }
    std::vector<uint8_t> res(ecLen, 0);
    for (uint8_t b : data) {
        uint8_t factor = b ^ res[0];
        memmove(res.data(), res.data() + 1, ecLen - 1);
        res[ecLen - 1] = 0;
        for (int j = 0; j < ecLen; j++) {
            res[j] ^= GfMul(gen[j], factor);
        }
    }
    return res;
}

} // namespace

// --- BrightnessController ---

BrightnessController::BrightnessController() = default;
BrightnessController::~BrightnessController() = default;

int BrightnessController::ReadInitial(HMONITOR mon) {
    int pct = 75;
    if (!WmiGetBrightness(pct)) {
        DxvaGetBrightness(mon, pct);
    }
    return std::clamp(pct, 0, 100);
}

void BrightnessController::ApplyAsync(int targetPct, HMONITOR mon) {
    struct BrightArg { int pct; HMONITOR mon; };
    auto* arg = new BrightArg{targetPct, mon};
    QueueUserWorkItem([](LPVOID p) -> DWORD {
        std::unique_ptr<BrightArg> a(static_cast<BrightArg*>(p));
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (!WmiSetBrightness(a->pct)) {
            DxvaSetBrightness(a->mon, a->pct);
        }
        CoUninitialize();
        return 0;
    }, arg, WT_EXECUTEDEFAULT);
}

int BrightnessController::Adjust(int deltaPct, HMONITOR mon) {
    int target = 75;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!initialized_) {
            cachedPct_ = ReadInitial(mon);
            initialized_ = true;
        }
        cachedPct_ = std::clamp(cachedPct_ + deltaPct, 5, 100);
        target = cachedPct_;
    }
    ApplyAsync(target, mon);
    return target;
}

// --- LyricsClient ---

LyricsClient::LyricsClient() = default;
LyricsClient::~LyricsClient() = default;

void LyricsClient::RequestTrack(const std::wstring& title, const std::wstring& artist) {
    if (title.empty()) return;
    std::wstring key = title + L"|" + artist;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (key == currentKey_) return;
        currentKey_ = key;
        lines_.clear();
        loading_ = true;
    }

    struct ReqArg {
        LyricsClient* self;
        std::wstring key;
        std::wstring title;
        std::wstring artist;
    };
    auto* arg = new ReqArg{this, key, title, artist};
    QueueUserWorkItem([](LPVOID p) -> DWORD {
        std::unique_ptr<ReqArg> a(static_cast<ReqArg*>(p));
        std::vector<LyricLine> parsed;

        HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (hSess) {
            WinHttpSetTimeouts(hSess, 3000, 3000, 3000, 4000);
            HINTERNET hConn = WinHttpConnect(hSess, L"lrclib.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (hConn) {
                std::wstring path = L"/api/get?track_name=" + UrlEnc(a->title);
                if (!a->artist.empty()) path += L"&artist_name=" + UrlEnc(a->artist);
                HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr,
                                                    WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
                if (hReq) {
                    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                        WinHttpReceiveResponse(hReq, nullptr)) {
                        DWORD statusCode = 0, sz = sizeof(statusCode);
                        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                            nullptr, &statusCode, &sz, nullptr);
                        if (statusCode == 200) {
                            std::string body;
                            DWORD avail = 0;
                            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                                std::string chunk(avail, '\0');
                                DWORD read = 0;
                                if (WinHttpReadData(hReq, chunk.data(), avail, &read)) {
                                    body.append(chunk.data(), read);
                                }
                                if (body.size() > 256 * 1024) break;
                            }
                            std::string syn = ExtractJsonStrField(body, "syncedLyrics");
                            if (!syn.empty()) parsed = ParseLrc(syn, true);
                            else {
                                std::string pln = ExtractJsonStrField(body, "plainLyrics");
                                if (!pln.empty()) parsed = ParseLrc(pln, false);
                            }
                        }
                    }
                    WinHttpCloseHandle(hReq);
                }
                WinHttpCloseHandle(hConn);
            }
            WinHttpCloseHandle(hSess);
        }

        std::lock_guard<std::mutex> lk(a->self->mu_);
        if (a->self->currentKey_ == a->key) {
            a->self->lines_ = std::move(parsed);
            a->self->loading_ = false;
        }
        return 0;
    }, arg, WT_EXECUTEDEFAULT);
}

void LyricsClient::GetSnapshot(std::vector<LyricLine>& outLines, bool& outLoading) const {
    std::lock_guard<std::mutex> lk(mu_);
    outLines = lines_;
    outLoading = loading_;
}

// --- QR Code Encoder ---

bool EncodeQrMatrix(const std::string& text, std::vector<uint8_t>& outModules, int& outSize) {
    struct VerCfg { int ver; int size; int dataCw; int ecCw; int alignPos; };
    static constexpr VerCfg kVers[] = {
        {1, 21, 19, 7, -1},
        {2, 25, 34, 10, 18},
        {3, 29, 55, 15, 22},
        {4, 33, 80, 20, 26}
    };
    const VerCfg* cfg = nullptr;
    for (const auto& v : kVers) {
        if (static_cast<int>(text.size()) + 2 <= v.dataCw) { cfg = &v; break; }
    }
    if (!cfg) return false;

    const int N = cfg->size;
    outSize = N;

    // Bit stream: Byte mode (0100), 8-bit length, payload, terminator, pad bytes
    std::vector<uint8_t> bits;
    auto pushBits = [&](uint32_t val, int len) {
        for (int i = len - 1; i >= 0; i--) bits.push_back((val >> i) & 1);
    };
    pushBits(0b0100, 4);
    pushBits(static_cast<uint32_t>(text.size()), 8);
    for (unsigned char c : text) pushBits(c, 8);
    int totalDataBits = cfg->dataCw * 8;
    int term = std::min(4, totalDataBits - static_cast<int>(bits.size()));
    pushBits(0, term);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> dataCw;
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) b = static_cast<uint8_t>((b << 1) | bits[i + j]);
        dataCw.push_back(b);
    }
    for (int pad = 0; static_cast<int>(dataCw.size()) < cfg->dataCw; pad++) {
        dataCw.push_back((pad % 2 == 0) ? 0xEC : 0x11);
    }
    std::vector<uint8_t> ecc = RsCompute(dataCw, cfg->ecCw);
    std::vector<uint8_t> allCw = dataCw;
    allCw.insert(allCw.end(), ecc.begin(), ecc.end());

    // Build function grid
    std::vector<uint8_t> mod(N * N, 0);
    std::vector<uint8_t> isFunc(N * N, 0);
    auto setFunc = [&](int r, int c, bool dark) {
        if (r >= 0 && r < N && c >= 0 && c < N) {
            mod[r * N + c] = dark ? 1 : 0;
            isFunc[r * N + c] = 1;
        }
    };
    auto drawFinder = [&](int r0, int c0) {
        for (int dr = -1; dr <= 7; dr++) {
            for (int dc = -1; dc <= 7; dc++) {
                int dist = std::max(std::abs(dr - 3), std::abs(dc - 3));
                bool dark = (dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6) && (dist == 0 || dist == 1 || dist == 3);
                setFunc(r0 + dr, c0 + dc, dark);
            }
        }
    };
    drawFinder(0, 0);
    drawFinder(0, N - 7);
    drawFinder(N - 7, 0);

    if (cfg->alignPos > 0) {
        int a = cfg->alignPos;
        for (int dr = -2; dr <= 2; dr++) {
            for (int dc = -2; dc <= 2; dc++) {
                int dist = std::max(std::abs(dr), std::abs(dc));
                setFunc(a + dr, a + dc, dist != 1);
            }
        }
    }

    for (int i = 8; i < N - 8; i++) {
        setFunc(6, i, (i % 2) == 0);
        setFunc(i, 6, (i % 2) == 0);
    }
    setFunc(N - 8, 8, true);

    // Reserve format strips
    for (int i = 0; i <= 8; i++) {
        if (i != 6) { setFunc(8, i, false); setFunc(i, 8, false); }
    }
    for (int i = 0; i < 8; i++) setFunc(8, N - 1 - i, false);
    for (int i = 0; i < 7; i++) setFunc(N - 1 - i, 8, false);

    // Place data bits zig-zag
    size_t bitIdx = 0;
    size_t totalBits = allCw.size() * 8;
    for (int right = N - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < N; vert++) {
            for (int j = 0; j < 2; j++) {
                int c = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int r = upward ? (N - 1 - vert) : vert;
                if (!isFunc[r * N + c] && bitIdx < totalBits) {
                    uint8_t b = (allCw[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1;
                    mod[r * N + c] = b;
                    bitIdx++;
                }
            }
        }
    }

    // Try masks 0..3 and pick lowest penalty (fast & crisp)
    auto applyMaskAndFormat = [&](std::vector<uint8_t>& grid, int maskId) {
        for (int r = 0; r < N; r++) {
            for (int c = 0; c < N; c++) {
                if (isFunc[r * N + c]) continue;
                bool inv = false;
                if (maskId == 0) inv = ((r + c) % 2) == 0;
                else if (maskId == 1) inv = (r % 2) == 0;
                else if (maskId == 2) inv = (c % 3) == 0;
                else inv = ((r + c) % 3) == 0;
                if (inv) grid[r * N + c] ^= 1;
            }
        }
        int data = (1 << 3) | maskId; // EC L = 01
        int rem = data << 10;
        for (int i = 14; i >= 10; i--) {
            if ((rem >> i) & 1) rem ^= (0x537 << (i - 10));
        }
        int fmt = ((data << 10) | rem) ^ 0x5412;
        for (int i = 0; i <= 5; i++) grid[8 * N + i] = (fmt >> i) & 1;
        grid[8 * N + 7] = (fmt >> 6) & 1;
        grid[8 * N + 8] = (fmt >> 7) & 1;
        grid[7 * N + 8] = (fmt >> 8) & 1;
        for (int i = 9; i < 15; i++) grid[(14 - i) * N + 8] = (fmt >> i) & 1;
        for (int i = 0; i < 8; i++) grid[8 * N + (N - 1 - i)] = (fmt >> i) & 1;
        for (int i = 8; i < 15; i++) grid[(N - 15 + i) * N + 8] = (fmt >> i) & 1;
    };

    int bestScore = 1e9;
    std::vector<uint8_t> bestGrid;
    for (int m = 0; m < 4; m++) {
        std::vector<uint8_t> g = mod;
        applyMaskAndFormat(g, m);
        int score = 0;
        for (int r = 0; r < N; r++) {
            int run = 1;
            for (int c = 1; c < N; c++) {
                if (g[r * N + c] == g[r * N + c - 1]) {
                    run++;
                    if (run == 5) score += 3;
                    else if (run > 5) score += 1;
                } else run = 1;
            }
        }
        for (int c = 0; c < N; c++) {
            int run = 1;
            for (int r = 1; r < N; r++) {
                if (g[r * N + c] == g[(r - 1) * N + c]) {
                    run++;
                    if (run == 5) score += 3;
                    else if (run > 5) score += 1;
                } else run = 1;
            }
        }
        if (score < bestScore) {
            bestScore = score;
            bestGrid = std::move(g);
        }
    }
    outModules = std::move(bestGrid);
    return true;
}

// --- PhoneShareServer ---

PhoneShareServer::PhoneShareServer() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
}

PhoneShareServer::~PhoneShareServer() {
    Stop();
}

static std::string DetectLanIp() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
    connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    sockaddr_in local{};
    int len = sizeof(local);
    std::string ip = "127.0.0.1";
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
        char buf[64]{};
        if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) ip = buf;
    }
    closesocket(s);
    return ip;
}

bool PhoneShareServer::Start(const std::wstring& shelfDir, OnFilesCb onFiles, OnTextCb onText, GetShelfCb getShelf) {
    if (running_) return true;
    shelfDir_ = shelfDir;
    onFiles_ = std::move(onFiles);
    onText_ = std::move(onText);
    getShelf_ = std::move(getShelf);

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    BOOL opt = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    uint16_t boundPort = 0;
    for (uint16_t p = 8765; p <= 8775; p++) {
        addr.sin_port = htons(p);
        if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            boundPort = p;
            break;
        }
    }
    if (boundPort == 0 || listen(s, 8) != 0) {
        closesocket(s);
        return false;
    }

    listenSock_ = static_cast<uintptr_t>(s);
    GUID g1{};
    CoCreateGuid(&g1);
    char tokBuf[32];
    snprintf(tokBuf, sizeof(tokBuf), "%08lx%04x%04x",
             static_cast<unsigned long>(g1.Data1), g1.Data2, g1.Data3);
    token_ = tokBuf;

    std::string ip = DetectLanIp();
    std::string urlUtf8 = "http://" + ip + ":" + std::to_string(boundPort) + "/?t=" + token_;
    url_ = Utf8ToWide(urlUtf8);
    EncodeQrMatrix(urlUtf8, qrModules_, qrSize_);

    running_ = true;
    thread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<PhoneShareServer*>(p)->ServerLoop();
        return 0;
    }, this, 0, nullptr);
    return true;
}

void PhoneShareServer::Stop() {
    running_ = false;
    if (listenSock_ != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(listenSock_));
        listenSock_ = ~uintptr_t(0);
    }
    if (thread_) {
        WaitForSingleObject(thread_, 2000);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
}

void PhoneShareServer::ServerLoop() {
    SOCKET ls = static_cast<SOCKET>(listenSock_);
    while (running_) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(ls, &fds);
        timeval tv{0, 200000};
        if (select(0, &fds, nullptr, nullptr, &tv) > 0 && FD_ISSET(ls, &fds)) {
            SOCKET cs = accept(ls, nullptr, nullptr);
            if (cs != INVALID_SOCKET) {
                HandleClient(static_cast<uintptr_t>(cs));
            }
        }
    }
}

static std::string UrlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            unsigned int v = 0;
            if (sscanf_s(s.substr(i + 1, 2).c_str(), "%x", &v) == 1) {
                out += static_cast<char>(v);
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out += ' ';
            continue;
        }
        out += s[i];
    }
    return out;
}

void PhoneShareServer::HandleClient(uintptr_t clientSock) {
    SOCKET cs = static_cast<SOCKET>(clientSock);
    DWORD ioTimeoutMs = 5000;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));

    std::string req;
    char buf[4096];
    size_t hdrEnd = std::string::npos;
    while (req.size() < 65536) {
        int n = recv(cs, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
        hdrEnd = req.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) break;
    }
    if (hdrEnd == std::string::npos) { closesocket(cs); return; }

    std::string hdr = req.substr(0, hdrEnd);
    std::string body = req.substr(hdrEnd + 4);

    size_t cl = 0;
    auto clPos = hdr.find("Content-Length:");
    if (clPos == std::string::npos) clPos = hdr.find("content-length:");
    if (clPos != std::string::npos) cl = static_cast<size_t>(_atoi64(hdr.c_str() + clPos + 15));
    cl = std::min<size_t>(cl, 25 * 1024 * 1024);

    while (body.size() < cl) {
        int n = recv(cs, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body.append(buf, n);
    }
    if (body.size() > cl && cl > 0) body.resize(cl);

    auto sendResp = [&](const char* code, const char* ctype, const std::string& data) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << "\r\nContent-Type: " << ctype
            << "\r\nContent-Length: " << data.size() << "\r\nConnection: close\r\n\r\n";
        std::string h = oss.str();
        send(cs, h.data(), static_cast<int>(h.size()), 0);
        if (!data.empty()) send(cs, data.data(), static_cast<int>(data.size()), 0);
    };

    std::istringstream ls(hdr);
    std::string method, target;
    ls >> method >> target;

    std::string pathOnly = target;
    std::string queryStr;
    if (auto qm = target.find('?'); qm != std::string::npos) {
        pathOnly = target.substr(0, qm);
        queryStr = target.substr(qm + 1);
    }

    auto extractParam = [&](const std::string& key) -> std::string {
        size_t pos = 0;
        std::string prefix = key + "=";
        while (pos < queryStr.size()) {
            size_t amp = queryStr.find('&', pos);
            std::string part = (amp == std::string::npos) ? queryStr.substr(pos) : queryStr.substr(pos, amp - pos);
            if (part.rfind(prefix, 0) == 0) return UrlDecode(part.substr(prefix.size()));
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
        return {};
    };

    auto constTimeEq = [](const std::string& a, const std::string& b) -> bool {
        if (a.size() != b.size() || a.empty()) return false;
        unsigned char diff = 0;
        for (size_t i = 0; i < a.size(); i++) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
        return diff == 0;
    };

    std::string reqTok = extractParam("t");
    if (!constTimeEq(reqTok, token_)) {
        sendResp("403 Forbidden", "text/plain", "Unauthorized: scan the QR code from FluidicIsland.");
        closesocket(cs);
        return;
    }

    if (method == "GET" && pathOnly == "/") {
        std::string html = R"HTML(<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>FluidicIsland Drop</title><style>
body{font-family:system-ui,sans-serif;background:#0c111d;color:#eef4ff;margin:0;padding:18px;max-width:480px;margin:auto}
.card{background:#161f33;border:1px solid #2b3956;border-radius:16px;padding:16px;margin-bottom:14px}
h2{margin:0 0 10px;font-size:18px;color:#5ac8fa}
button,input[type=file]{width:100%;padding:12px;border-radius:10px;border:0;background:#2678ff;color:#fff;font-weight:600;margin-top:8px}
textarea{width:100%;box-sizing:border-box;background:#0b101b;color:#fff;border:1px solid #2c3b59;border-radius:10px;padding:10px;min-height:70px}
a{color:#7cd4ff;display:block;padding:8px 0;text-decoration:none;border-bottom:1px solid #24304a}
#st{font-size:13px;color:#74f0b0;margin-top:8px}
</style></head><body>
<div class="card"><h2>FluidicIsland Wi-Fi Drop</h2>
<input id="f" type="file" multiple><button onclick="sendFiles()">Send Files to PC</button>
<div id="st"></div></div>
<div class="card"><h2>Send Text / Link to Clipboard</h2>
<textarea id="t" placeholder="Paste text or URL..."></textarea>
<button onclick="sendText()">Send to PC Clipboard</button></div>
<div class="card"><h2>Files on PC Shelf</h2><div id="list">Loading...</div></div>
<script>
const tok=new URLSearchParams(location.search).get('t')||'';
async function sendFiles(){
 const fs=document.getElementById('f').files;
 for(const f of fs){
  document.getElementById('st').textContent='Uploading '+f.name+'...';
  await fetch('/upload?t='+encodeURIComponent(tok)+'&name='+encodeURIComponent(f.name),{method:'POST',body:f});
 }
 document.getElementById('st').textContent=fs.length?'Sent to PC Shelf!':'Pick a file first.';
 load();
}
async function sendText(){
 const v=document.getElementById('t').value; if(!v) return;
 await fetch('/text?t='+encodeURIComponent(tok),{method:'POST',body:v});
 document.getElementById('t').value='';
 document.getElementById('st').textContent='Copied to PC Clipboard!';
}
async function load(){
 const r=await fetch('/list?t='+encodeURIComponent(tok)); const arr=await r.json();
 const listEl=document.getElementById('list');
 if(!arr.length){ listEl.textContent='Shelf is empty'; return; }
 const nodes=arr.map((x,i)=>{ const a=document.createElement('a'); a.href='/file/'+i+'?t='+encodeURIComponent(tok); a.textContent=x; return a; });
 listEl.replaceChildren(...nodes);
}
load();
</script></body></html>)HTML";
        sendResp("200 OK", "text/html; charset=utf-8", html);
    } else if (method == "POST" && pathOnly == "/upload") {
        std::string fname = extractParam("name");
        if (fname.empty()) fname = "phone_upload.bin";
        std::wstring wname = Utf8ToWide(fname);
        if (auto sl = wname.find_last_of(L"\\/"); sl != std::wstring::npos) wname = wname.substr(sl + 1);
        std::wstring clean;
        for (wchar_t c : wname) {
            if (c < 32 || c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') clean += L'_';
            else clean += c;
        }
        while (!clean.empty() && (clean.front() == L'.' || clean.front() == L' ')) clean.erase(clean.begin());
        while (!clean.empty() && (clean.back() == L'.' || clean.back() == L' ')) clean.pop_back();
        if (clean.empty() || clean == L"." || clean == L"..") clean = L"phone_upload.bin";
        std::wstring outPath = shelfDir_ + L"\\" + clean;
        std::ofstream ofs(WideToUtf8(outPath), std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
            ofs.close();
            if (onFiles_) onFiles_({outPath});
            sendResp("200 OK", "text/plain", "OK");
        } else {
            sendResp("500 Error", "text/plain", "Write failed");
        }
    } else if (method == "POST" && pathOnly == "/text") {
        if (!body.empty() && onText_) onText_(Utf8ToWide(body));
        sendResp("200 OK", "text/plain", "OK");
    } else if (method == "GET" && pathOnly == "/list") {
        std::string j = "[";
        if (getShelf_) {
            auto items = getShelf_();
            for (size_t i = 0; i < items.size(); i++) {
                if (i > 0) j += ",";
                j += "\"" + WideToUtf8(JsonEscape(items[i].name)) + "\"";
            }
        }
        j += "]";
        sendResp("200 OK", "application/json", j);
    } else if (method == "GET" && pathOnly.rfind("/file/", 0) == 0) {
        size_t idx = static_cast<size_t>(atoi(pathOnly.c_str() + 6));
        std::vector<ShelfItem> items = getShelf_ ? getShelf_() : std::vector<ShelfItem>{};
        if (idx < items.size()) {
            std::ifstream ifs(WideToUtf8(items[idx].path), std::ios::binary);
            if (ifs.is_open()) {
                std::string fdata((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                sendResp("200 OK", "application/octet-stream", fdata);
            } else sendResp("404 Not Found", "text/plain", "Missing");
        } else sendResp("404 Not Found", "text/plain", "Not found");
    } else {
        sendResp("404 Not Found", "text/plain", "Not found");
    }
    closesocket(cs);
}

// --- CameraMirror (On-Demand Media Foundation Webcam Preview) ---

CameraMirror::CameraMirror() = default;
CameraMirror::~CameraMirror() { Stop(); }

bool CameraMirror::Start() {
    if (running_) return true;
    running_ = true;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        static_cast<CameraMirror*>(p)->CaptureLoop();
        return 0;
    }, this, 0, nullptr);
    return thread_ != nullptr;
}

void CameraMirror::Stop() {
    running_ = false;
    if (stopEvent_) SetEvent(stopEvent_);
    if (thread_) {
        WaitForSingleObject(thread_, 2000);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    std::lock_guard<std::mutex> lk(mu_);
    frame_.clear();
    width_ = 0;
    height_ = 0;
}

bool CameraMirror::GetFrame(std::vector<uint8_t>& outBgra, int& outW, int& outH, uint64_t& outVer) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (frame_.empty() || width_ <= 0 || height_ <= 0) return false;
    if (outVer == frameVer_) return true;
    outBgra = frame_;
    outW = width_;
    outH = height_;
    outVer = frameVer_;
    return true;
}

void CameraMirror::CaptureLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION))) {
        running_ = false;
        CoUninitialize();
        return;
    }

    ComPtr<IMFAttributes> attr;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    ComPtr<IMFMediaSource> source;
    ComPtr<IMFSourceReader> reader;

    if (SUCCEEDED(MFCreateAttributes(attr.Put(), 1)) &&
        SUCCEEDED(attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) &&
        SUCCEEDED(MFEnumDeviceSources(attr.Get(), &devices, &count)) && count > 0) {
        if (SUCCEEDED(devices[0]->ActivateObject(IID_PPV_ARGS(source.Put()))) && source) {
            ComPtr<IMFAttributes> rAttr;
            MFCreateAttributes(rAttr.Put(), 1);
            if (rAttr) rAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            MFCreateSourceReaderFromMediaSource(source.Get(), rAttr.Get(), reader.Put());
        }
        for (UINT32 i = 0; i < count; i++) devices[i]->Release();
        CoTaskMemFree(devices);
    }

    UINT32 w = 0, h = 0;
    if (reader) {
        ComPtr<IMFMediaType> mt;
        if (SUCCEEDED(MFCreateMediaType(mt.Put()))) {
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt.Get());
        }
        ComPtr<IMFMediaType> curType;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, curType.Put())) && curType) {
            MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &w, &h);
        }
    }

    if (!reader || w == 0 || h == 0) {
        running_ = false;
        if (source) source->Shutdown();
        MFShutdown();
        CoUninitialize();
        return;
    }

    while (running_ && WaitForSingleObject(stopEvent_, 33) == WAIT_TIMEOUT) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, sample.Put()))) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(buf.Put())) || !buf) continue;
        BYTE* ptr = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buf->Lock(&ptr, nullptr, &len)) && ptr && len >= w * h * 4) {
            std::vector<uint8_t> flipped(w * h * 4);
            for (UINT32 y = 0; y < h; y++) {
                const uint8_t* srcRow = ptr + y * w * 4;
                uint8_t* dstRow = flipped.data() + y * w * 4;
                for (UINT32 x = 0; x < w; x++) {
                    UINT32 sx = w - 1 - x; // Horizontal mirror
                    dstRow[x * 4 + 0] = srcRow[sx * 4 + 0];
                    dstRow[x * 4 + 1] = srcRow[sx * 4 + 1];
                    dstRow[x * 4 + 2] = srcRow[sx * 4 + 2];
                    dstRow[x * 4 + 3] = 255;
                }
            }
            buf->Unlock();
            std::lock_guard<std::mutex> lk(mu_);
            frame_ = std::move(flipped);
            width_ = static_cast<int>(w);
            height_ = static_cast<int>(h);
            frameVer_++;
        } else if (ptr) {
            buf->Unlock();
        }
    }

    reader.Reset();
    if (source) source->Shutdown();
    MFShutdown();
    CoUninitialize();
}

// --- WeatherMonitor (Open-Meteo + IP Geo, Zero API Key) ---

namespace {

std::string HttpsGetStr(const wchar_t* host, const std::wstring& path) {
    std::string body;
    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) return body;
    WinHttpSetTimeouts(hSess, 3500, 3500, 3500, 4500);
    if (HINTERNET hConn = WinHttpConnect(hSess, host, INTERNET_DEFAULT_HTTPS_PORT, 0)) {
        if (HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
            if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD code = 0, sz = sizeof(code);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
                if (code == 200) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                        std::string chunk(avail, '\0');
                        DWORD read = 0;
                        if (WinHttpReadData(hReq, chunk.data(), avail, &read)) body.append(chunk.data(), read);
                        if (body.size() > 64 * 1024) break;
                    }
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConn);
    }
    WinHttpCloseHandle(hSess);
    return body;
}

bool ExtractJsonNum(const std::string& json, size_t startAt, const char* key, double& outVal) {
    std::string pat = std::string("\"") + key + "\":";
    size_t pos = json.find(pat, startAt);
    if (pos == std::string::npos) return false;
    pos += pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    if (pos >= json.size()) return false;
    if (json[pos] == '"') pos++;
    char* endPtr = nullptr;
    double v = strtod(json.c_str() + pos, &endPtr);
    if (endPtr == json.c_str() + pos) return false;
    outVal = v;
    return true;
}

std::wstring WmoToCondition(int code) {
    if (code == 0) return L"Clear";
    if (code <= 2) return L"Partly Cloudy";
    if (code == 3) return L"Cloudy";
    if (code == 45 || code == 48) return L"Fog";
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return L"Rain";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return L"Snow";
    if (code >= 95) return L"Storm";
    return L"Mild";
}

} // namespace

WeatherMonitor::WeatherMonitor() = default;
WeatherMonitor::~WeatherMonitor() = default;

void WeatherMonitor::Refresh(bool force) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (info_.loading) return;
        auto now = std::chrono::steady_clock::now();
        if (!force && hasFetched_ && std::chrono::duration_cast<std::chrono::minutes>(now - lastFetch_).count() < 20) {
            return;
        }
        info_.loading = true;
    }

    QueueUserWorkItem([](LPVOID p) -> DWORD {
        auto* self = static_cast<WeatherMonitor*>(p);
        WeatherInfo next;

        double lat = 0.0, lon = 0.0;
        bool hasGeo = false;
        std::string geo = HttpsGetStr(L"get.geojs.io", L"/v1/ip/geo.json");
        if (!geo.empty()) {
            double la = 0.0, lo = 0.0;
            if (ExtractJsonNum(geo, 0, "latitude", la) && ExtractJsonNum(geo, 0, "longitude", lo)) {
                lat = la; lon = lo; hasGeo = true;
                std::string city = ExtractJsonStrField(geo, "city");
                next.city = Utf8ToWide(city);
            }
        }
        if (!hasGeo) {
            std::string geo2 = HttpsGetStr(L"ipwho.is", L"/");
            if (!geo2.empty()) {
                double la = 0.0, lo = 0.0;
                if (ExtractJsonNum(geo2, 0, "latitude", la) && ExtractJsonNum(geo2, 0, "longitude", lo)) {
                    lat = la; lon = lo; hasGeo = true;
                    next.city = Utf8ToWide(ExtractJsonStrField(geo2, "city"));
                }
            }
        }

        if (hasGeo) {
            wchar_t fpath[256];
            swprintf_s(fpath, L"/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code,is_day", lat, lon);
            std::string fc = HttpsGetStr(L"api.open-meteo.com", fpath);
            size_t curPos = fc.find("\"current\":");
            if (curPos != std::string::npos) {
                double temp = 0.0, wcode = 0.0, isd = 1.0;
                if (ExtractJsonNum(fc, curPos, "temperature_2m", temp)) {
                    ExtractJsonNum(fc, curPos, "weather_code", wcode);
                    ExtractJsonNum(fc, curPos, "is_day", isd);
                    next.tempC = temp;
                    next.weatherCode = static_cast<int>(wcode);
                    next.isDay = (isd > 0.5);
                    next.condition = WmoToCondition(next.weatherCode);
                    next.ready = true;
                }
            }

            wchar_t apath[256];
            swprintf_s(apath, L"/v1/air-quality?latitude=%.4f&longitude=%.4f&current=us_aqi", lat, lon);
            std::string aq = HttpsGetStr(L"air-quality-api.open-meteo.com", apath);
            size_t aqPos = aq.find("\"current\":");
            if (aqPos != std::string::npos) {
                double aqiVal = -1.0;
                if (ExtractJsonNum(aq, aqPos, "us_aqi", aqiVal)) {
                    next.aqi = static_cast<int>(std::round(aqiVal));
                }
            }
        }

        std::lock_guard<std::mutex> lk(self->mu_);
        if (next.ready) {
            self->info_ = next;
            self->hasFetched_ = true;
            self->lastFetch_ = std::chrono::steady_clock::now();
        }
        self->info_.loading = false;
        return 0;
    }, this, WT_EXECUTEDEFAULT);
}

WeatherInfo WeatherMonitor::GetSnapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return info_;
}

// --- Wallpaper Accent Sampler ---

bool SampleWallpaperAccent(D2D1_COLOR_F& outColor) {
    wchar_t wpPath[MAX_PATH]{};
    if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, wpPath, 0) || wpPath[0] == L'\0') return false;
    if (GetFileAttributesW(wpPath) == INVALID_FILE_ATTRIBUTES) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put())))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromFilename(wpPath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.Put())) ||
        FAILED(dec->GetFrame(0, frame.Put())) ||
        FAILED(wic->CreateBitmapScaler(scaler.Put())) ||
        FAILED(scaler->Initialize(frame.Get(), 16, 16, WICBitmapInterpolationModeFant)) ||
        FAILED(wic->CreateFormatConverter(conv.Put())) ||
        FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    uint8_t px[16 * 16 * 4]{};
    if (FAILED(conv->CopyPixels(nullptr, 16 * 4, sizeof(px), px))) return false;

    double sumR = 0.0, sumG = 0.0, sumB = 0.0, totalW = 0.0;
    for (int i = 0; i < 256; i++) {
        float b = px[i * 4 + 0] / 255.0f;
        float g = px[i * 4 + 1] / 255.0f;
        float r = px[i * 4 + 2] / 255.0f;
        float mx = std::max({r, g, b});
        float mn = std::min({r, g, b});
        float sat = mx - mn;
        float w = 0.05f + sat * 2.0f; // weight all pixels more evenly
        sumR += r * w; sumG += g * w; sumB += b * w; totalW += w;
    }
    if (totalW <= 0.001f) return false; // very lenient
    float ar = static_cast<float>(sumR / totalW);
    float ag = static_cast<float>(sumG / totalW);
    float ab = static_cast<float>(sumB / totalW);
    outColor = D2D1::ColorF(ar, ag, ab, 1.0f);
    return true;
}

static bool SampleDualPaletteFromFile(const std::wstring& path, D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary) {
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put()))) || !wic)
        return false;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.Put())) ||
        FAILED(dec->GetFrame(0, frame.Put())) ||
        FAILED(wic->CreateBitmapScaler(scaler.Put())) ||
        FAILED(scaler->Initialize(frame.Get(), 16, 16, WICBitmapInterpolationModeFant)) ||
        FAILED(wic->CreateFormatConverter(conv.Put())) ||
        FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    uint8_t px[16 * 16 * 4]{};
    if (FAILED(conv->CopyPixels(nullptr, 16 * 4, sizeof(px), px))) return false;

    double sumR = 0.0, sumG = 0.0, sumB = 0.0, totalW = 0.0;
    struct Px { float r, g, b, w; };
    std::vector<Px> samples;
    samples.reserve(256);
    for (int i = 0; i < 256; i++) {
        float b = px[i * 4 + 0] / 255.0f;
        float g = px[i * 4 + 1] / 255.0f;
        float r = px[i * 4 + 2] / 255.0f;
        float a = px[i * 4 + 3] / 255.0f;
        if (a < 0.25f) continue;
        r = std::min(1.0f, r / a);
        g = std::min(1.0f, g / a);
        b = std::min(1.0f, b / a);
        float mx = std::max({r, g, b});
        float mn = std::min({r, g, b});
        float sat = mx - mn;
        float lum = 0.299f * r + 0.587f * g + 0.114f * b;
        float w = (0.14f + sat * 3.4f) * ((lum > 0.12f && lum < 0.92f) ? 1.0f : 0.30f);
        sumR += r * w; sumG += g * w; sumB += b * w; totalW += w;
        samples.push_back({r, g, b, w});
    }
    if (totalW <= 0.01) return false;

    auto boostColor = [](float r, float g, float b) -> D2D1_COLOR_F {
        float mx = std::max({r, g, b});
        if (mx < 0.72f && mx > 0.04f) {
            float k = 0.78f / mx;
            r = std::min(1.0f, r * k);
            g = std::min(1.0f, g * k);
            b = std::min(1.0f, b * k);
        }
        return {r, g, b, 1.0f};
    };

    float pr = static_cast<float>(sumR / totalW);
    float pg = static_cast<float>(sumG / totalW);
    float pb = static_cast<float>(sumB / totalW);
    outPrimary = boostColor(pr, pg, pb);

    double sR = 0.0, sG = 0.0, sB = 0.0, sW = 0.0;
    for (const auto& s : samples) {
        float dist = std::fabs(s.r - pr) + std::fabs(s.g - pg) + std::fabs(s.b - pb);
        if (dist > 0.26f) {
            float w2 = s.w * dist;
            sR += s.r * w2; sG += s.g * w2; sB += s.b * w2; sW += w2;
        }
    }
    if (sW > 0.02) {
        outSecondary = boostColor(static_cast<float>(sR / sW), static_cast<float>(sG / sW), static_cast<float>(sB / sW));
    } else {
        outSecondary = {
            std::min(1.0f, outPrimary.r * 0.70f + 0.26f),
            std::min(1.0f, outPrimary.g * 0.74f + 0.24f),
            std::min(1.0f, outPrimary.b * 0.80f + 0.30f),
            1.0f
        };
    }
    return true;
}

bool SampleFluidicWallPalette(int kind, int shaderIdx, const std::wstring& mediaPath,
                            D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary) {
    static const D2D1_COLOR_F kPalA[8] = {
        {0.18f, 0.88f, 0.78f, 1.0f}, {0.62f, 0.36f, 0.98f, 1.0f},
        {0.14f, 0.96f, 0.52f, 1.0f}, {0.96f, 0.28f, 0.68f, 1.0f},
        {0.16f, 0.76f, 0.96f, 1.0f}, {0.34f, 0.62f, 1.00f, 1.0f},
        {0.98f, 0.54f, 0.20f, 1.0f}, {0.52f, 0.68f, 0.94f, 1.0f}
    };
    static const D2D1_COLOR_F kPalB[8] = {
        {0.42f, 0.46f, 0.98f, 1.0f}, {0.96f, 0.32f, 0.74f, 1.0f},
        {0.10f, 0.72f, 0.96f, 1.0f}, {0.98f, 0.58f, 0.22f, 1.0f},
        {0.10f, 0.92f, 0.74f, 1.0f}, {0.64f, 0.40f, 0.98f, 1.0f},
        {0.94f, 0.22f, 0.52f, 1.0f}, {0.34f, 0.44f, 0.68f, 1.0f}
    };
    int sidx = std::clamp(shaderIdx, 0, 7);
    outPrimary = kPalA[sidx];
    outSecondary = kPalB[sidx];
    if (kind == 0 || mediaPath.empty()) return true;

    std::vector<std::wstring> cands;
    if (kind == 2) {
        cands.push_back(mediaPath);
    } else {
        auto slash = mediaPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            std::wstring dir = mediaPath.substr(0, slash);
            cands.push_back(dir + L"\\thumbnail.jpg");
            cands.push_back(dir + L"\\thumbnail.png");
            cands.push_back(dir + L"\\preview.gif");
            auto slash2 = dir.find_last_of(L"\\/");
            if (slash2 != std::wstring::npos) {
                std::wstring folder = dir.substr(slash2 + 1);
                wchar_t env[MAX_PATH]{};
                if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\FluidicWall\\ThumbCache", env, MAX_PATH) > 0) {
                    cands.push_back(std::wstring(env) + L"\\" + folder + L".jpg");
                }
            }
        }
    }
    for (const auto& p : cands) {
        if (SampleDualPaletteFromFile(p, outPrimary, outSecondary)) return true;
    }
    return false;
}

// --- SampleScreenPalette: BitBlt + GetDIBits from foreground window center ---
bool SampleScreenPalette(HWND hwnd, D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;

    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, 128);
    if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
        _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        _wcsicmp(cls, L"SHELLDLL_DefView") == 0 || _wcsicmp(cls, L"FluidicIslandStageWnd") == 0 ||
        wcsncmp(cls, L"FluidicWall", 11) == 0) {
        return false;
    }

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    int w = wr.right - wr.left;
    int h = wr.bottom - wr.top;
    if (w < 120 || h < 80) return false;

    // Sample only the compact center region of the window directly to avoid full-screen DIB allocation
    int sampleW = std::clamp(w / 4, 60, 160);
    int sampleH = std::clamp(h / 4, 40, 120);
    sampleW = std::min(sampleW, w);
    sampleH = std::min(sampleH, h);
    int sx = wr.left + (w - sampleW) / 2;
    int sy = wr.top + (h - sampleH) / 2;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc) { ReleaseDC(nullptr, screenDc); return false; }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sampleW;
    bmi.bmiHeader.biHeight = -sampleH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dibBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dibBmp || !bits) {
        if (dibBmp) DeleteObject(dibBmp);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ oldBmp = SelectObject(memDc, dibBmp);

    if (!BitBlt(memDc, 0, 0, sampleW, sampleH, screenDc, sx, sy, SRCCOPY)) {
        SelectObject(memDc, oldBmp);
        DeleteObject(dibBmp);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    uint8_t* px = static_cast<uint8_t*>(bits);
    int stride = sampleW * 4;

    double sumR = 0, sumG = 0, sumB = 0, sumW = 0;
    int nsamples = 0;
    std::vector<int> sampleBuf;
    sampleBuf.reserve(2048 * 3);

    for (int y = 0; y < sampleH; y += 2) {
        for (int x = 0; x < sampleW; x += 2) {
            if (nsamples >= 2048) break;
            uint8_t* p = px + y * stride + x * 4;
            float b = p[0] / 255.0f;
            float g = p[1] / 255.0f;
            float r = p[2] / 255.0f;
            float mx = std::max({r, g, b});
            float mn = std::min({r, g, b});
            float sat = mx - mn;
            float lum = 0.299f * r + 0.587f * g + 0.114f * b;
            float weight = (0.12f + sat * 3.0f) * ((lum > 0.12f && lum < 0.90f) ? 1.0f : 0.25f);
            if (weight <= 0.01f) continue;
            sumR += r * weight; sumG += g * weight; sumB += b * weight; sumW += weight;
            sampleBuf.push_back(static_cast<int>(r * 255));
            sampleBuf.push_back(static_cast<int>(g * 255));
            sampleBuf.push_back(static_cast<int>(b * 255));
            nsamples++;
        }
        if (nsamples >= 2048) break;
    }

    SelectObject(memDc, oldBmp);
    DeleteObject(dibBmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);

    if (sumW <= 0.01) return false;

    // Primary = weighted average
    float pr = static_cast<float>(sumR / sumW);
    float pg = static_cast<float>(sumG / sumW);
    float pb = static_cast<float>(sumB / sumW);

    // Secondary = color furthest from primary (vibrant contrast)
    float bestDist = 0.0f;
    float sr = pr, sg = pg, sb = pb;
    for (int i = 0; i < nsamples; i++) {
        float r = sampleBuf[i * 3 + 0] / 255.0f;
        float g = sampleBuf[i * 3 + 1] / 255.0f;
        float b = sampleBuf[i * 3 + 2] / 255.0f;
        float dist = std::fabs(r - pr) + std::fabs(g - pg) + std::fabs(b - pb);
        if (dist > bestDist && dist > 0.15f) {
            bestDist = dist;
            sr = r; sg = g; sb = b;
        }
    }

    outPrimary = D2D1::ColorF(pr, pg, pb, 1.0f);
    outSecondary = D2D1::ColorF(sr, sg, sb, 1.0f);
    return true;
}

// --- ExtractDualPaletteFromWic: extract vibrant primary + secondary from cover art bytes ---
bool ExtractDualPaletteFromWic(const uint8_t* artBytes, size_t artByteCount,
                               D2D1_COLOR_F& outPrimary, D2D1_COLOR_F& outSecondary) {
    if (!artBytes || artByteCount == 0) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.Put())))) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.Put()))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<uint8_t*>(artBytes),
                                           static_cast<DWORD>(artByteCount)))) return false;

    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr,
                                            WICDecodeMetadataCacheOnLoad, dec.Put()))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.Put()))) return false;

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(scaler.Put()))) return false;
    if (FAILED(scaler->Initialize(frame.Get(), 32, 32, WICBitmapInterpolationModeFant))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.Put()))) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;

    uint8_t px[32 * 32 * 4]{};
    if (FAILED(conv->CopyPixels(nullptr, 32 * 4, sizeof(px), px))) return false;

    double sumR = 0, sumG = 0, sumB = 0, sumW = 0;
    int samples[1024 * 3] = {0};
    int nsamples = 0;

    for (int i = 0; i < 32 * 32; i++) {
        float b = px[i * 4 + 0] / 255.0f;
        float g = px[i * 4 + 1] / 255.0f;
        float r = px[i * 4 + 2] / 255.0f;
        float a = px[i * 4 + 3] / 255.0f;
        if (a < 0.25f) continue;
        r = std::min(1.0f, r / a);
        g = std::min(1.0f, g / a);
        b = std::min(1.0f, b / a);
        float mx = std::max({r, g, b});
        float mn = std::min({r, g, b});
        float sat = mx - mn;
        float lum = 0.299f * r + 0.587f * g + 0.114f * b;
        float weight = (0.14f + sat * 3.4f) * ((lum > 0.12f && lum < 0.92f) ? 1.0f : 0.30f);
        if (weight <= 0.01f) continue;
        sumR += r * weight; sumG += g * weight; sumB += b * weight; sumW += weight;
        samples[nsamples * 3 + 0] = static_cast<int>(r * 255);
        samples[nsamples * 3 + 1] = static_cast<int>(g * 255);
        samples[nsamples * 3 + 2] = static_cast<int>(b * 255);
        nsamples++;
    }

    if (sumW <= 0.01) return false;

    float pr = static_cast<float>(sumR / sumW);
    float pg = static_cast<float>(sumG / sumW);
    float pb = static_cast<float>(sumB / sumW);

    auto boostColor = [](float r, float g, float b) -> D2D1_COLOR_F {
        float mx = std::max({r, g, b});
        if (mx < 0.72f && mx > 0.04f) {
            float k = 0.78f / mx;
            r = std::min(1.0f, r * k);
            g = std::min(1.0f, g * k);
            b = std::min(1.0f, b * k);
        }
        return D2D1::ColorF(r, g, b, 1.0f);
    };

    outPrimary = boostColor(pr, pg, pb);

    // Secondary = color furthest from primary
    float bestDist = 0.0f;
    float sr = pr * 0.70f + 0.26f, sg = pg * 0.74f + 0.24f, sb = pb * 0.80f + 0.30f;
    for (int i = 0; i < nsamples; i++) {
        float r = samples[i * 3 + 0] / 255.0f;
        float g = samples[i * 3 + 1] / 255.0f;
        float b = samples[i * 3 + 2] / 255.0f;
        float dist = std::fabs(r - pr) + std::fabs(g - pg) + std::fabs(b - pb);
        if (dist > bestDist && dist > 0.15f) {
            bestDist = dist;
            sr = r; sg = g; sb = b;
        }
    }
    outSecondary = boostColor(sr, sg, sb);
    return true;
}
