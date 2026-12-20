#include "knowledge_vault.hpp"
#include <winhttp.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstring>

namespace fs = std::filesystem;

namespace {

std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring ToLowerW(const std::wstring& s) {
    std::wstring o = s;
    for (auto& c : o) c = static_cast<wchar_t>(towlower(c));
    return o;
}

std::wstring SanitizeField(std::wstring s) {
    for (auto& c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
        if (c == L'|') c = L'/';
    }
    return TrimW(s);
}

std::vector<std::wstring> SplitPipe(const std::wstring& line) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= line.size()) {
        size_t pos = line.find(L'|', start);
        if (pos == std::wstring::npos) {
            out.push_back(line.substr(start));
            break;
        }
        out.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

std::wstring JoinSemicolon(const std::vector<std::wstring>& items) {
    std::wstring out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += L";;";
        std::wstring s = items[i];
        for (size_t p = 0; (p = s.find(L";;", p)) != std::wstring::npos;) {
            s.replace(p, 2, L";");
        }
        out += SanitizeField(s);
    }
    return out;
}

std::vector<std::wstring> SplitSemicolon(const std::wstring& s) {
    std::vector<std::wstring> out;
    if (s.empty()) return out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(L";;", start);
        if (pos == std::wstring::npos) {
            auto part = TrimW(s.substr(start));
            if (!part.empty()) out.push_back(part);
            break;
        }
        auto part = TrimW(s.substr(start, pos - start));
        if (!part.empty()) out.push_back(part);
        start = pos + 2;
    }
    return out;
}

// --- Minimal RFC 1951 DEFLATE decompressor (for PDF FlateDecode & DOCX XML) ---
struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t bytePos = 0;
    uint32_t bitBuf = 0;
    int bitCnt = 0;

    bool Ensure(int n) {
        while (bitCnt < n) {
            if (bytePos >= size) return false;
            bitBuf |= static_cast<uint32_t>(data[bytePos++]) << bitCnt;
            bitCnt += 8;
        }
        return true;
    }
    uint32_t ReadBits(int n) {
        if (!Ensure(n)) return 0;
        uint32_t v = bitBuf & ((1u << n) - 1u);
        bitBuf >>= n;
        bitCnt -= n;
        return v;
    }
    void AlignByte() {
        int drop = bitCnt & 7;
        bitBuf >>= drop;
        bitCnt -= drop;
    }
    bool ReadBytes(uint8_t* dst, size_t n) {
        AlignByte();
        while (n > 0 && bitCnt >= 8) {
            *dst++ = static_cast<uint8_t>(bitBuf & 0xFF);
            bitBuf >>= 8;
            bitCnt -= 8;
            --n;
        }
        if (bytePos + n > size) return false;
        if (n > 0) {
            std::memcpy(dst, data + bytePos, n);
            bytePos += n;
        }
        return true;
    }
};

struct HuffTable {
    static constexpr int MAX_BITS = 15;
    int count[MAX_BITS + 1]{};
    int symbol[320]{};
    int numSyms = 0;

    bool Build(const int* lengths, int n) {
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < n; ++i) {
            if (lengths[i] > MAX_BITS) return false;
            count[lengths[i]]++;
        }
        int offs[MAX_BITS + 1]{};
        for (int len = 1; len < MAX_BITS; ++len) {
            offs[len + 1] = offs[len] + count[len];
        }
        numSyms = 0;
        for (int sym = 0; sym < n; ++sym) {
            if (lengths[sym] != 0) {
                symbol[offs[lengths[sym]]++] = sym;
                numSyms++;
            }
        }
        return true;
    }

    int Decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= MAX_BITS; ++len) {
            if (!br.Ensure(1)) return -1;
            code |= static_cast<int>(br.ReadBits(1));
            int c = count[len];
            if (code - c < first) {
                return symbol[index + (code - first)];
            }
            index += c;
            first += c;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

bool InflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut = 4 * 1024 * 1024) {
    out.clear();
    if (!src || srcLen == 0) return false;
    BitReader br{src, srcLen};

    static const int kLenBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const int kLenExtra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const int kDistBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const int kDistExtra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const int kClOrder[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    int bfinal = 0;
    do {
        if (!br.Ensure(3)) return false;
        bfinal = static_cast<int>(br.ReadBits(1));
        int btype = static_cast<int>(br.ReadBits(2));
        if (btype == 0) {
            uint8_t hdr[4]{};
            if (!br.ReadBytes(hdr, 4)) return false;
            uint16_t len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
            uint16_t nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
            if (static_cast<uint16_t>(~len) != nlen) return false;
            if (out.size() + len > maxOut) return false;
            size_t old = out.size();
            out.resize(old + len);
            if (!br.ReadBytes(out.data() + old, len)) return false;
        } else if (btype == 1 || btype == 2) {
            HuffTable litTab, distTab;
            if (btype == 1) {
                int ll[288]{}, dl[32]{};
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                litTab.Build(ll, 288);
                distTab.Build(dl, 32);
            } else {
                if (!br.Ensure(14)) return false;
                int hlit = static_cast<int>(br.ReadBits(5)) + 257;
                int hdist = static_cast<int>(br.ReadBits(5)) + 1;
                int hclen = static_cast<int>(br.ReadBits(4)) + 4;
                if (hlit > 286 || hdist > 30) return false;
                int clLens[19]{};
                for (int i = 0; i < hclen; ++i) clLens[kClOrder[i]] = static_cast<int>(br.ReadBits(3));
                HuffTable clTab;
                if (!clTab.Build(clLens, 19)) return false;

                int lens[320]{};
                int idx = 0;
                while (idx < hlit + hdist) {
                    int sym = clTab.Decode(br);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        lens[idx++] = sym;
                    } else {
                        int rep = 0, val = 0;
                        if (sym == 16) {
                            if (idx == 0) return false;
                            val = lens[idx - 1];
                            rep = 3 + static_cast<int>(br.ReadBits(2));
                        } else if (sym == 17) {
                            rep = 3 + static_cast<int>(br.ReadBits(3));
                        } else {
                            rep = 11 + static_cast<int>(br.ReadBits(7));
                        }
                        while (rep-- > 0 && idx < hlit + hdist) lens[idx++] = val;
                    }
                }
                if (!litTab.Build(lens, hlit) || !distTab.Build(lens + hlit, hdist)) return false;
            }

            while (true) {
                int sym = litTab.Decode(br);
                if (sym < 0) return false;
                if (sym < 256) {
                    if (out.size() >= maxOut) return true;
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    int lIdx = sym - 257;
                    if (lIdx < 0 || lIdx >= 29) return false;
                    int length = kLenBase[lIdx] + static_cast<int>(br.ReadBits(kLenExtra[lIdx]));
                    int dSym = distTab.Decode(br);
                    if (dSym < 0 || dSym >= 30) return false;
                    int dist = kDistBase[dSym] + static_cast<int>(br.ReadBits(kDistExtra[dSym]));
                    if (dist <= 0 || static_cast<size_t>(dist) > out.size()) return false;
                    if (out.size() + length > maxOut) return true;
                    for (int k = 0; k < length; ++k) {
                        out.push_back(out[out.size() - static_cast<size_t>(dist)]);
                    }
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);
    return true;
}

bool InflateZlib(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    if (!src || len < 6) return false;
    if ((src[0] & 0x0F) != 8) return false;
    size_t hdr = 2;
    if (src[1] & 0x20) hdr += 4; // FDICT
    if (hdr >= len) return false;
    return InflateRaw(src + hdr, len - hdr, out);
}

std::string ExtractPdfPrintableStrings(const std::string& content) {
    std::string out;
    bool inParen = false;
    bool esc = false;
    std::string cur;
    for (size_t i = 0; i < content.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(content[i]);
        if (!inParen) {
            if (c == '(') {
                inParen = true;
                cur.clear();
            }
        } else {
            if (esc) {
                if (c == 'n') cur.push_back('\n');
                else if (c == 'r' || c == 't') cur.push_back(' ');
                else if (c >= 32 && c < 127) cur.push_back(static_cast<char>(c));
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == ')') {
                inParen = false;
                if (!cur.empty()) {
                    out += cur;
                    out.push_back(' ');
                }
                if (i + 2 < content.size() && (content[i + 1] == 'T' || content[i + 2] == 'T')) {
                    if (out.size() > 2 && out.back() == ' ') out.push_back('\n');
                }
            } else if (c >= 32 && c < 127) {
                cur.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

std::wstring ExtractPdfText(const std::string& rawBytes) {
    std::string combined;
    size_t pos = 0;
    while (pos < rawBytes.size() && combined.size() < 260000) {
        size_t sPos = rawBytes.find("stream", pos);
        if (sPos == std::string::npos) break;
        size_t dataStart = sPos + 6;
        if (dataStart < rawBytes.size() && rawBytes[dataStart] == '\r') ++dataStart;
        if (dataStart < rawBytes.size() && rawBytes[dataStart] == '\n') ++dataStart;
        size_t ePos = rawBytes.find("endstream", dataStart);
        if (ePos == std::string::npos) break;

        size_t dictBeg = (sPos > 256) ? (sPos - 256) : 0;
        std::string dict = rawBytes.substr(dictBeg, sPos - dictBeg);
        std::string chunk = rawBytes.substr(dataStart, ePos - dataStart);
        if (dict.find("FlateDecode") != std::string::npos) {
            std::vector<uint8_t> dec;
            if (InflateZlib(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size(), dec) && !dec.empty()) {
                std::string s(reinterpret_cast<const char*>(dec.data()), dec.size());
                if (s.find("BT") != std::string::npos || s.find("Tj") != std::string::npos || s.find("TJ") != std::string::npos) {
                    combined += ExtractPdfPrintableStrings(s) + "\n";
                }
            }
        } else if (chunk.find("BT") != std::string::npos && (chunk.find("Tj") != std::string::npos || chunk.find("TJ") != std::string::npos)) {
            combined += ExtractPdfPrintableStrings(chunk) + "\n";
        }
        pos = ePos + 9;
    }

    if (combined.size() < 40) {
        // Fallback: readable ASCII runs inside PDF
        std::string run;
        for (unsigned char c : rawBytes) {
            if ((c >= 32 && c < 127) || c == '\n') run.push_back(static_cast<char>(c));
            else {
                if (run.size() >= 18) { combined += run; combined.push_back('\n'); }
                run.clear();
            }
            if (combined.size() > 120000) break;
        }
    }
    return Utf8ToWide(combined);
}

std::wstring ExtractDocxText(const std::string& zipBytes) {
    // Minimal ZIP central/local header scanner for word/document.xml
    const uint8_t* p = reinterpret_cast<const uint8_t*>(zipBytes.data());
    size_t n = zipBytes.size();
    std::string xml;
    for (size_t i = 0; i + 30 < n; ++i) {
        if (p[i] == 'P' && p[i + 1] == 'K' && p[i + 2] == 3 && p[i + 3] == 4) {
            uint16_t method = static_cast<uint16_t>(p[i + 8] | (p[i + 9] << 8));
            uint32_t compSz = static_cast<uint32_t>(p[i + 18] | (p[i + 19] << 8) | (p[i + 20] << 16) | (p[i + 21] << 24));
            uint16_t fnLen = static_cast<uint16_t>(p[i + 26] | (p[i + 27] << 8));
            uint16_t exLen = static_cast<uint16_t>(p[i + 28] | (p[i + 29] << 8));
            size_t fnStart = i + 30;
            size_t dataStart = fnStart + fnLen + exLen;
            if (dataStart + compSz <= n && fnLen == 17 && std::memcmp(p + fnStart, "word/document.xml", 17) == 0) {
                if (method == 0) {
                    xml.assign(reinterpret_cast<const char*>(p + dataStart), compSz);
                } else if (method == 8) {
                    std::vector<uint8_t> dec;
                    if (InflateRaw(p + dataStart, compSz, dec)) {
                        xml.assign(reinterpret_cast<const char*>(dec.data()), dec.size());
                    }
                }
                break;
            }
        }
    }
    if (xml.empty()) return {};
    std::string text;
    bool inTag = false;
    std::string tag;
    for (char c : xml) {
        if (c == '<') {
            inTag = true;
            tag.clear();
        } else if (c == '>') {
            inTag = false;
            if (tag == "/w:p" || tag == "w:br") text.push_back('\n');
            else if (tag == "w:tab") text.push_back(' ');
        } else if (inTag) {
            if (tag.size() < 24) tag.push_back(c);
        } else {
            text.push_back(c);
        }
    }
    return Utf8ToWide(text);
}

std::vector<std::wstring> TokenizeTerms(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t ch : s) {
        wchar_t lc = static_cast<wchar_t>(towlower(ch));
        if ((lc >= L'a' && lc <= L'z') || (lc >= L'0' && lc <= L'9')) {
            cur.push_back(lc);
        } else {
            if (cur.size() >= 3) out.push_back(cur);
            cur.clear();
        }
        if (out.size() > 600) break;
    }
    if (cur.size() >= 3) out.push_back(cur);
    return out;
}

std::wstring StripHtmlToText(const std::string& html) {
    std::string out;
    out.reserve(std::min<size_t>(html.size(), 65536));
    bool inTag = false, inScript = false;
    std::string tag;
    for (size_t i = 0; i < html.size() && out.size() < 32768; ++i) {
        char c = html[i];
        if (c == '<') {
            inTag = true;
            tag.clear();
        } else if (c == '>') {
            inTag = false;
            for (auto& tc : tag) tc = static_cast<char>(tolower(static_cast<unsigned char>(tc)));
            if (tag.rfind("script", 0) == 0 || tag.rfind("style", 0) == 0) inScript = true;
            else if (tag.rfind("/script", 0) == 0 || tag.rfind("/style", 0) == 0) inScript = false;
            else if (!out.empty() && out.back() != ' ' && out.back() != '\n') out.push_back(' ');
        } else if (inTag) {
            if (tag.size() < 16) tag.push_back(c);
        } else if (!inScript) {
            if (c == '\r' || c == '\n' || c == '\t') {
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
            } else {
                out.push_back(c);
            }
        }
    }
    return Utf8ToWide(out);
}

bool HttpFetchText(const std::wstring& url, std::string& outBody) {
    outBody.clear();
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;

    HINTERNET hSess = WinHttpOpen(L"FluidicIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 4000, 5000, 5000, 6000);
    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    bool ok = false;
    if (hReq && WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        if (status >= 200 && status < 400) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && outBody.size() < 512000) {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (WinHttpReadData(hReq, chunk.data(), avail, &read) && read > 0) {
                    outBody.append(chunk.data(), read);
                } else break;
            }
            ok = !outBody.empty();
        }
    }
    if (hReq) WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

} // namespace

KnowledgeVault::KnowledgeVault() {
    vaultDir_ = GetDataDir() + L"\\vault";
    CreateDirectoryW(vaultDir_.c_str(), nullptr);
    // Default clean Morning Routine steps (user can customize anytime)
    morning_.steps = {
        L"Show Today's To-Dos & Upcoming Deadlines",
        L"Check Weather & Morning Brief",
        L"Open Scratchpad Summary"
    };
}

std::wstring KnowledgeVault::TodayIso() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

std::wstring KnowledgeVault::NowTimeShort() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%02d:%02d", st.wHour, st.wMinute);
    return buf;
}

uint64_t KnowledgeVault::HashTextFnv1a(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring KnowledgeVault::ExtractTextFromFile(const std::wstring& filePath) {
    std::error_code ec;
    auto fsz = fs::file_size(fs::path(filePath), ec);
    if (ec || fsz == 0 || fsz > 2 * 1024 * 1024) return {}; // 2 MB cap like Nus

    std::ifstream in(fs::path(filePath), std::ios::binary);
    if (!in) return {};
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::wstring ext = ToLowerW(fs::path(filePath).extension().wstring());

    if (ext == L".pdf") return ExtractPdfText(raw);
    if (ext == L".docx") return ExtractDocxText(raw);
    if (ext == L".md" || ext == L".txt" || ext == L".csv" || ext == L".json" || ext == L".ics" || ext == L".log") {
        if (raw.size() > 160000) raw.resize(160000);
        return Utf8ToWide(raw);
    }
    return {};
}

void KnowledgeVault::Load() {
    std::lock_guard<std::mutex> lk(mu_);
    folders_.clear();
    deadlines_.clear();
    routines_.clear();
    guides_.clear();
    watches_.clear();
    diary_.clear();

    auto readLines = [](const std::wstring& p) {
        std::vector<std::wstring> lines;
        std::ifstream in(fs::path(p), std::ios::binary);
        if (!in) return lines;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) lines.push_back(Utf8ToWide(line));
        }
        return lines;
    };

    for (const auto& l : readLines(vaultDir_ + L"\\folders.txt")) {
        auto f = SplitPipe(l);
        if (f.size() >= 3) {
            VaultFolder vf;
            vf.enabled = (f[0] == L"1");
            vf.label = f[1];
            vf.path = f[2];
            folders_.push_back(std::move(vf));
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\deadlines.txt")) {
        auto f = SplitPipe(l);
        if (f.size() >= 5) {
            CourseDeadline d;
            d.done = (f[0] == L"1");
            d.dateIso = f[1];
            d.course = f[2];
            d.title = f[3];
            d.weight = f[4];
            if (f.size() >= 6) d.id = f[5];
            deadlines_.push_back(std::move(d));
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\routines.txt")) {
        auto f = SplitPipe(l);
        if (f.size() >= 3) {
            SavedRoutine r;
            r.id = f[0];
            r.name = f[1];
            r.steps = SplitSemicolon(f[2]);
            if (f.size() >= 4) r.createdDate = f[3];
            routines_.push_back(std::move(r));
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\guides.txt")) {
        auto f = SplitPipe(l);
        if (f.size() >= 7) {
            FadingGuide g;
            g.id = f[0];
            g.title = f[1];
            g.targetHint = f[2];
            g.completions = _wtoi(f[3].c_str());
            g.lastSec = _wtof(f[4].c_str());
            g.bestSec = _wtof(f[5].c_str());
            g.steps = SplitSemicolon(f[6]);
            guides_.push_back(std::move(g));
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\watches.txt")) {
        auto f = SplitPipe(l);
        if (f.size() >= 5) {
            PageWatch w;
            w.id = f[0];
            w.changed = (f[1] == L"1");
            w.lastHash = std::wcstoull(f[2].c_str(), nullptr, 10);
            w.label = f[3];
            w.url = f[4];
            if (f.size() >= 6) w.lastDiffPreview = f[5];
            watches_.push_back(std::move(w));
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\morning.txt")) {
        if (l.rfind(L"enabled=", 0) == 0) morning_.enabled = (l.substr(8) == L"1");
        else if (l.rfind(L"mode=", 0) == 0) morning_.mode = std::clamp(_wtoi(l.substr(5).c_str()), 0, 2);
        else if (l.rfind(L"lastRun=", 0) == 0) morning_.lastRunDate = l.substr(8);
        else if (l.rfind(L"steps=", 0) == 0) {
            auto st = SplitSemicolon(l.substr(6));
            if (!st.empty()) morning_.steps = std::move(st);
        }
    }
    for (const auto& l : readLines(vaultDir_ + L"\\diary.md")) {
        if (l.rfind(L"- **", 0) == 0) {
            size_t eTime = l.find(L"**", 4);
            if (eTime != std::wstring::npos) {
                DiaryEntry de;
                de.timeStr = l.substr(4, eTime - 4);
                std::wstring rest = TrimW(l.substr(eTime + 2));
                size_t arrow = rest.find(L" -> ");
                if (arrow != std::wstring::npos) {
                    de.prompt = TrimW(rest.substr(0, arrow));
                    de.summary = TrimW(rest.substr(arrow + 4));
                } else {
                    de.prompt = rest;
                }
                diary_.push_back(std::move(de));
            }
        }
    }

    // Seed useful default folder once if empty? Keep clean unless user attaches folders,
    // plus default starter routine if empty so user can test 1-click routine immediately.
    if (routines_.empty()) {
        routines_.push_back({L"r1", L"Study Setup", {L"open browser", L"start 25 min timer"}, TodayIso()});
    }
    ComputeCrunchWeeksLocked();
    RebuildConstellationLocked();
}

void KnowledgeVault::Save() {
    std::lock_guard<std::mutex> lk(mu_);
    auto writeLines = [](const std::wstring& p, const std::vector<std::wstring>& lines) {
        std::ofstream out(fs::path(p), std::ios::binary | std::ios::trunc);
        if (!out) return;
        for (const auto& l : lines) {
            std::string u = WideToUtf8(l);
            out.write(u.data(), static_cast<std::streamsize>(u.size()));
            out.write("\n", 1);
        }
    };

    std::vector<std::wstring> fLines, dLines, rLines, gLines, wLines, mLines;
    for (const auto& vf : folders_) {
        fLines.push_back((vf.enabled ? L"1|" : L"0|") + SanitizeField(vf.label) + L"|" + SanitizeField(vf.path));
    }
    writeLines(vaultDir_ + L"\\folders.txt", fLines);

    for (const auto& d : deadlines_) {
        dLines.push_back((d.done ? L"1|" : L"0|") + SanitizeField(d.dateIso) + L"|" + SanitizeField(d.course) + L"|" +
                         SanitizeField(d.title) + L"|" + SanitizeField(d.weight) + L"|" + SanitizeField(d.id));
    }
    writeLines(vaultDir_ + L"\\deadlines.txt", dLines);

    for (const auto& r : routines_) {
        rLines.push_back(SanitizeField(r.id) + L"|" + SanitizeField(r.name) + L"|" + JoinSemicolon(r.steps) + L"|" + SanitizeField(r.createdDate));
    }
    writeLines(vaultDir_ + L"\\routines.txt", rLines);

    for (const auto& g : guides_) {
        wchar_t nums[64];
        swprintf_s(nums, L"%d|%.2f|%.2f", g.completions, g.lastSec, g.bestSec);
        gLines.push_back(SanitizeField(g.id) + L"|" + SanitizeField(g.title) + L"|" + SanitizeField(g.targetHint) +
                         L"|" + nums + L"|" + JoinSemicolon(g.steps));
    }
    writeLines(vaultDir_ + L"\\guides.txt", gLines);

    for (const auto& w : watches_) {
        wLines.push_back(SanitizeField(w.id) + L"|" + (w.changed ? L"1" : L"0") + L"|" + std::to_wstring(w.lastHash) +
                         L"|" + SanitizeField(w.label) + L"|" + SanitizeField(w.url) + L"|" + SanitizeField(w.lastDiffPreview));
    }
    writeLines(vaultDir_ + L"\\watches.txt", wLines);

    mLines.push_back(std::wstring(L"enabled=") + (morning_.enabled ? L"1" : L"0"));
    mLines.push_back(L"mode=" + std::to_wstring(morning_.mode));
    mLines.push_back(L"lastRun=" + SanitizeField(morning_.lastRunDate));
    mLines.push_back(L"steps=" + JoinSemicolon(morning_.steps));
    writeLines(vaultDir_ + L"\\morning.txt", mLines);
}

bool KnowledgeVault::AddFolder(const std::wstring& folderPath) {
    if (folderPath.empty()) return false;
    std::error_code ec;
    if (!fs::is_directory(fs::path(folderPath), ec)) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& f : folders_) {
            if (_wcsicmp(f.path.c_str(), folderPath.c_str()) == 0) return false;
        }
        VaultFolder vf;
        vf.path = folderPath;
        vf.label = fs::path(folderPath).filename().wstring();
        if (vf.label.empty()) vf.label = folderPath;
        vf.enabled = true;
        folders_.push_back(std::move(vf));
    }
    Save();
    ReindexFolders();
    return true;
}

void KnowledgeVault::ToggleFolder(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= folders_.size()) return;
        folders_[idx].enabled = !folders_[idx].enabled;
    }
    Save();
    ReindexFolders();
}

void KnowledgeVault::RemoveFolder(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= folders_.size()) return;
        folders_.erase(folders_.begin() + static_cast<ptrdiff_t>(idx));
    }
    Save();
    ReindexFolders();
}

void KnowledgeVault::ReindexFolders() {
    std::vector<VaultFolder> snap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap = folders_;
    }

    std::vector<VaultDoc> newDocs;
    static const wchar_t* kAllowed[] = {L".md", L".txt", L".pdf", L".docx", L".ics", L".csv", L".json"};
    static const wchar_t* kSkipDirs[] = {L".git", L"node_modules", L"build", L"dist", L"out", L"venv", L".venv", L"__pycache__", L".next", L"target", L"appdata"};
    for (auto& vf : snap) {
        vf.fileCount = 0;
        if (!vf.enabled) continue;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(fs::path(vf.path), fs::directory_options::skip_permission_denied, ec), end;
             it != end && vf.fileCount < 200; it.increment(ec)) {
            if (ec) continue;
            if (it->is_directory(ec)) {
                std::wstring dn = ToLowerW(it->path().filename().wstring());
                bool skip = (!dn.empty() && dn[0] == L'.');
                for (const wchar_t* sd : kSkipDirs) {
                    if (dn == sd) { skip = true; break; }
                }
                if (skip) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            auto fsz = it->file_size(ec);
            if (ec || fsz == 0 || fsz > 2 * 1024 * 1024) continue;
            std::wstring ext = ToLowerW(it->path().extension().wstring());
            bool ok = false;
            for (const wchar_t* ae : kAllowed) if (ext == ae) { ok = true; break; }
            if (!ok) continue;

            std::wstring txt = ExtractTextFromFile(it->path().wstring());
            if (txt.empty()) continue;
            VaultDoc doc;
            doc.path = it->path().wstring();
            doc.name = it->path().filename().wstring();
            doc.folderLabel = vf.label;
            doc.ext = ext;
            doc.text = std::move(txt);
            doc.topTerms = TokenizeTerms(doc.name + L" " + doc.text);
            newDocs.push_back(std::move(doc));
            vf.fileCount++;
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < folders_.size() && i < snap.size(); ++i) {
        if (folders_[i].path == snap[i].path) folders_[i].fileCount = snap[i].fileCount;
    }
    docs_ = std::move(newDocs);
    RebuildConstellationLocked();
}

std::vector<VaultFolder> KnowledgeVault::GetFolders() const {
    std::lock_guard<std::mutex> lk(mu_);
    return folders_;
}

std::vector<VaultDoc> KnowledgeVault::GetDocs() const {
    std::lock_guard<std::mutex> lk(mu_);
    return docs_;
}

std::vector<VaultDoc> KnowledgeVault::QueryRelevant(const std::wstring& query, size_t maxResults) {
    auto qTerms = TokenizeTerms(query);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& d : docs_) d.lit = false;
    if (qTerms.empty() || docs_.empty()) {
        RebuildConstellationLocked();
        return {};
    }

    struct Scored { size_t idx; double score; };
    std::vector<Scored> scored;
    for (size_t i = 0; i < docs_.size(); ++i) {
        std::unordered_map<std::wstring, int> freq;
        for (const auto& t : docs_[i].topTerms) freq[t]++;
        double s = 0.0;
        std::wstring lowName = ToLowerW(docs_[i].name);
        for (const auto& qt : qTerms) {
            auto it = freq.find(qt);
            if (it != freq.end()) s += 1.0 + std::log(1.0 + it->second);
            if (lowName.find(qt) != std::wstring::npos) s += 3.0;
        }
        if (s > 0.1) scored.push_back({i, s});
    }
    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) { return a.score > b.score; });

    std::vector<VaultDoc> res;
    for (size_t i = 0; i < std::min(maxResults, scored.size()); ++i) {
        docs_[scored[i].idx].lit = true;
        res.push_back(docs_[scored[i].idx]);
    }
    RebuildConstellationLocked();
    return res;
}

void KnowledgeVault::ClearLitNodes() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& d : docs_) d.lit = false;
    RebuildConstellationLocked();
}

std::vector<ConstellationNode> KnowledgeVault::GetConstellation() const {
    std::lock_guard<std::mutex> lk(mu_);
    return nodes_;
}

int KnowledgeVault::IngestFile(const std::wstring& filePath, const std::wstring& aiExtractedLines) {
    std::wstring txt = ExtractTextFromFile(filePath);
    if (txt.empty() && aiExtractedLines.empty()) return 0;

    std::wstring fn = fs::path(filePath).stem().wstring();
    std::wstring defaultCourse = fn.substr(0, std::min<size_t>(fn.size(), 18));
    int added = 0;

    std::vector<CourseDeadline> parsed;
    if (!aiExtractedLines.empty()) {
        std::wstringstream ss(aiExtractedLines);
        std::wstring line;
        while (std::getline(ss, line)) {
            line = TrimW(line);
            if (line.rfind(L"COURSE|", 0) == 0) {
                auto c = TrimW(line.substr(7));
                if (!c.empty()) defaultCourse = c.substr(0, 24);
            } else if (line.rfind(L"DEADLINE|", 0) == 0) {
                auto f = SplitPipe(line);
                if (f.size() >= 4) {
                    CourseDeadline d;
                    d.id = L"dl_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(parsed.size());
                    d.dateIso = TrimW(f[1]);
                    d.course = TrimW(f[2]).empty() ? defaultCourse : TrimW(f[2]);
                    d.title = TrimW(f[3]);
                    d.weight = (f.size() >= 5) ? TrimW(f[4]) : L"";
                    if (!d.title.empty()) parsed.push_back(std::move(d));
                }
            }
        }
    }

    // Offline / heuristic fallback if AI didn't supply lines
    if (parsed.empty() && !txt.empty()) {
        static const wchar_t* kKw[] = {L"midterm", L"final", L"exam", L"quiz", L"assignment", L"project", L"paper", L"lab", L"due", L"homework"};
        std::wstringstream ss(txt);
        std::wstring line;
        while (std::getline(ss, line) && parsed.size() < 12) {
            std::wstring lc = ToLowerW(line);
            bool hit = false;
            for (const wchar_t* kw : kKw) {
                if (lc.find(kw) != std::wstring::npos) { hit = true; break; }
            }
            if (!hit) continue;
            // Detect YYYY-MM-DD or MM/DD or Month DD
            std::wstring dateStr = TodayIso();
            for (size_t i = 0; i + 9 < line.size(); ++i) {
                if (iswdigit(line[i]) && iswdigit(line[i + 1]) && iswdigit(line[i + 2]) && iswdigit(line[i + 3]) &&
                    line[i + 4] == L'-' && iswdigit(line[i + 5]) && iswdigit(line[i + 6]) && line[i + 7] == L'-') {
                    dateStr = line.substr(i, 10);
                    break;
                }
            }
            std::wstring cleanTitle = TrimW(line);
            if (cleanTitle.size() > 54) cleanTitle = cleanTitle.substr(0, 51) + L"...";
            if (cleanTitle.size() >= 6) {
                CourseDeadline d;
                d.id = L"dl_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(parsed.size());
                d.dateIso = dateStr;
                d.course = defaultCourse;
                d.title = cleanTitle;
                parsed.push_back(std::move(d));
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        // Add doc into vault docs even if parent folder wasn't attached
        bool exists = false;
        for (auto& d : docs_) {
            if (_wcsicmp(d.path.c_str(), filePath.c_str()) == 0) {
                d.lit = true;
                d.courseTag = defaultCourse;
                exists = true;
                break;
            }
        }
        if (!exists && !txt.empty()) {
            VaultDoc vd;
            vd.path = filePath;
            vd.name = fs::path(filePath).filename().wstring();
            vd.folderLabel = L"Syllabi";
            vd.courseTag = defaultCourse;
            vd.ext = ToLowerW(fs::path(filePath).extension().wstring());
            vd.text = std::move(txt);
            vd.topTerms = TokenizeTerms(vd.name + L" " + vd.text);
            vd.lit = true;
            docs_.push_back(std::move(vd));
        }

        for (auto& nd : parsed) {
            bool dup = false;
            for (const auto& ex : deadlines_) {
                if (ex.title == nd.title && ex.dateIso == nd.dateIso) { dup = true; break; }
            }
            if (!dup) {
                deadlines_.push_back(std::move(nd));
                added++;
            }
        }
        std::sort(deadlines_.begin(), deadlines_.end(), [](const CourseDeadline& a, const CourseDeadline& b) {
            return a.dateIso < b.dateIso;
        });
        ComputeCrunchWeeksLocked();
        RebuildConstellationLocked();
    }
    Save();
    return added;
}

std::vector<CourseDeadline> KnowledgeVault::GetDeadlines() const {
    std::lock_guard<std::mutex> lk(mu_);
    return deadlines_;
}

void KnowledgeVault::ToggleDeadlineDone(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= deadlines_.size()) return;
        deadlines_[idx].done = !deadlines_[idx].done;
        RebuildConstellationLocked();
    }
    Save();
}

void KnowledgeVault::ComputeCrunchWeeksLocked() {
    std::unordered_map<std::wstring, int> prefixCount;
    for (const auto& d : deadlines_) {
        if (!d.done && d.dateIso.size() >= 7) prefixCount[d.dateIso.substr(0, 7)]++;
    }
    for (auto& d : deadlines_) {
        d.isCrunch = (!d.done && d.dateIso.size() >= 7 && prefixCount[d.dateIso.substr(0, 7)] >= 3);
    }
}

void KnowledgeVault::RebuildConstellationLocked() {
    nodes_.clear();
    // Root node
    nodes_.push_back({L"root", L"My Brain", 0, 0.50f, 0.50f, false, -1});

    std::unordered_map<std::wstring, int> groupIdx;
    std::vector<std::wstring> groups;
    for (const auto& f : folders_) if (f.enabled) groups.push_back(f.label);
    for (const auto& d : deadlines_) {
        if (!d.course.empty() && std::find(groups.begin(), groups.end(), d.course) == groups.end())
            groups.push_back(d.course);
    }
    for (const auto& doc : docs_) {
        std::wstring tag = doc.courseTag.empty() ? doc.folderLabel : doc.courseTag;
        if (!tag.empty() && std::find(groups.begin(), groups.end(), tag) == groups.end())
            groups.push_back(tag);
    }

    int ng = static_cast<int>(std::min<size_t>(groups.size(), 8));
    for (int i = 0; i < ng; ++i) {
        float ang = (6.283185f * i) / std::max(1, ng) - 1.57f;
        float x = 0.50f + 0.25f * std::cos(ang);
        float y = 0.50f + 0.26f * std::sin(ang);
        int idx = static_cast<int>(nodes_.size());
        groupIdx[groups[i]] = idx;
        nodes_.push_back({L"g_" + std::to_wstring(i), groups[i].substr(0, 14), 0, x, y, false, 0});
    }

    int satCount = 0;
    for (size_t i = 0; i < docs_.size() && satCount < 14; ++i) {
        std::wstring tag = docs_[i].courseTag.empty() ? docs_[i].folderLabel : docs_[i].courseTag;
        int pid = groupIdx.count(tag) ? groupIdx[tag] : 0;
        float ang = 0.45f * satCount;
        float x = std::clamp(nodes_[pid].x + 0.14f * std::cos(ang), 0.08f, 0.92f);
        float y = std::clamp(nodes_[pid].y + 0.16f * std::sin(ang), 0.10f, 0.90f);
        nodes_.push_back({L"doc_" + std::to_wstring(i), docs_[i].name.substr(0, 16), 1, x, y, docs_[i].lit, pid});
        if (docs_[i].lit && pid > 0) nodes_[pid].lit = true;
        satCount++;
    }

    int dlCount = 0;
    for (size_t i = 0; i < deadlines_.size() && dlCount < 8; ++i) {
        if (deadlines_[i].done) continue;
        int pid = groupIdx.count(deadlines_[i].course) ? groupIdx[deadlines_[i].course] : 0;
        float ang = 1.9f + 0.65f * dlCount;
        float x = std::clamp(nodes_[pid].x + 0.14f * std::cos(ang), 0.08f, 0.92f);
        float y = std::clamp(nodes_[pid].y + 0.16f * std::sin(ang), 0.10f, 0.90f);
        nodes_.push_back({L"dl_" + std::to_wstring(i), deadlines_[i].title.substr(0, 15), 2, x, y, deadlines_[i].isCrunch, pid});
        dlCount++;
    }
}

std::vector<SavedRoutine> KnowledgeVault::GetRoutines() const {
    std::lock_guard<std::mutex> lk(mu_);
    return routines_;
}

void KnowledgeVault::AddRoutine(const std::wstring& name, const std::vector<std::wstring>& steps) {
    if (name.empty() || steps.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        SavedRoutine r;
        r.id = L"r_" + std::to_wstring(GetTickCount64());
        r.name = SanitizeField(name);
        r.steps = steps;
        r.createdDate = TodayIso();
        routines_.insert(routines_.begin(), std::move(r));
        if (routines_.size() > 24) routines_.resize(24);
    }
    Save();
}

void KnowledgeVault::RemoveRoutine(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= routines_.size()) return;
        routines_.erase(routines_.begin() + static_cast<ptrdiff_t>(idx));
    }
    Save();
}

std::vector<FadingGuide> KnowledgeVault::GetGuides() const {
    std::lock_guard<std::mutex> lk(mu_);
    return guides_;
}

void KnowledgeVault::AddOrUpdateGuide(const std::wstring& title, const std::wstring& targetHint, const std::vector<std::wstring>& steps) {
    if (title.empty() || steps.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& g : guides_) {
            if (_wcsicmp(g.title.c_str(), title.c_str()) == 0) {
                g.steps = steps;
                g.targetHint = targetHint;
                Save();
                return;
            }
        }
        FadingGuide g;
        g.id = L"g_" + std::to_wstring(GetTickCount64());
        g.title = SanitizeField(title);
        g.targetHint = SanitizeField(targetHint);
        g.steps = steps;
        guides_.insert(guides_.begin(), std::move(g));
        if (guides_.size() > 24) guides_.resize(24);
    }
    Save();
}

void KnowledgeVault::RecordGuideCompletion(size_t idx, double elapsedSec) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= guides_.size()) return;
        auto& g = guides_[idx];
        g.completions++;
        g.lastSec = elapsedSec;
        if (g.bestSec <= 0.01 || elapsedSec < g.bestSec) g.bestSec = elapsedSec;
    }
    Save();
}

void KnowledgeVault::RemoveGuide(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= guides_.size()) return;
        guides_.erase(guides_.begin() + static_cast<ptrdiff_t>(idx));
    }
    Save();
}

std::vector<PageWatch> KnowledgeVault::GetWatches() const {
    std::lock_guard<std::mutex> lk(mu_);
    return watches_;
}

void KnowledgeVault::AddWatch(const std::wstring& url, const std::wstring& label) {
    if (url.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& w : watches_) {
            if (_wcsicmp(w.url.c_str(), url.c_str()) == 0) return;
        }
        PageWatch w;
        w.id = L"w_" + std::to_wstring(GetTickCount64());
        w.url = SanitizeField(url);
        w.label = label.empty() ? w.url.substr(0, 28) : SanitizeField(label);
        watches_.push_back(std::move(w));
        if (watches_.size() > 16) watches_.resize(16);
    }
    Save();
}

void KnowledgeVault::RemoveWatch(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= watches_.size()) return;
        watches_.erase(watches_.begin() + static_cast<ptrdiff_t>(idx));
    }
    Save();
}

void KnowledgeVault::ClearWatchFlag(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= watches_.size()) return;
        watches_[idx].changed = false;
    }
    Save();
}

bool KnowledgeVault::PollDueWatches(std::vector<std::wstring>& outChangedLabels) {
    outChangedLabels.clear();
    std::vector<PageWatch> snap;
    int64_t nowEp = static_cast<int64_t>(std::time(nullptr));
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& w : watches_) {
            if (w.lastCheckEpoch == 0 || (nowEp - w.lastCheckEpoch) >= w.checkIntervalMin * 60) {
                snap.push_back(w);
            }
        }
    }
    if (snap.empty()) return false;

    bool anyChanged = false;
    for (auto& w : snap) {
        std::string html;
        if (!HttpFetchText(w.url, html)) continue;
        std::wstring vis = StripHtmlToText(html);
        uint64_t h = HashTextFnv1a(vis);

        std::lock_guard<std::mutex> lk(mu_);
        for (auto& orig : watches_) {
            if (orig.id != w.id) continue;
            orig.lastCheckEpoch = nowEp;
            if (orig.lastHash != 0 && orig.lastHash != h) {
                orig.changed = true;
                orig.lastDiffPreview = vis.substr(0, std::min<size_t>(vis.size(), 140));
                outChangedLabels.push_back(orig.label);
                anyChanged = true;
            } else if (orig.lastHash == 0) {
                orig.lastDiffPreview = vis.substr(0, std::min<size_t>(vis.size(), 140));
            }
            orig.lastHash = h;
            break;
        }
    }
    if (anyChanged) Save();
    return anyChanged;
}

MorningConfig KnowledgeVault::GetMorningConfig() const {
    std::lock_guard<std::mutex> lk(mu_);
    return morning_;
}

void KnowledgeVault::SetMorningEnabled(bool on) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        morning_.enabled = on;
    }
    Save();
}

void KnowledgeVault::CycleMorningMode() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        morning_.mode = (morning_.mode + 1) % 3;
    }
    Save();
}

void KnowledgeVault::SetMorningSteps(const std::vector<std::wstring>& steps) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        morning_.steps = steps;
    }
    Save();
}

bool KnowledgeVault::ShouldOfferMorningToday() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!morning_.enabled || morning_.mode == 2) return false;
    return morning_.lastRunDate != TodayIso();
}

void KnowledgeVault::MarkMorningRanToday() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        morning_.lastRunDate = TodayIso();
    }
    Save();
}

void KnowledgeVault::AppendDiary(const std::wstring& prompt, const std::wstring& summary) {
    std::wstring line = L"- **" + NowTimeShort() + L"** " + SanitizeField(prompt) + L" -> " + SanitizeField(summary);
    {
        std::lock_guard<std::mutex> lk(mu_);
        diary_.push_back({NowTimeShort(), SanitizeField(prompt), SanitizeField(summary)});
        if (diary_.size() > 80) diary_.erase(diary_.begin());
    }
    std::ofstream out(fs::path(vaultDir_ + L"\\diary.md"), std::ios::binary | std::ios::app);
    if (out) {
        std::string u = WideToUtf8(line) + "\n";
        out.write(u.data(), static_cast<std::streamsize>(u.size()));
    }
}

std::vector<DiaryEntry> KnowledgeVault::GetRecentDiary(size_t maxItems) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<DiaryEntry> out;
    size_t n = std::min(maxItems, diary_.size());
    for (size_t i = 0; i < n; ++i) out.push_back(diary_[diary_.size() - 1 - i]);
    return out;
}

std::wstring KnowledgeVault::BuildPromptContext(const std::wstring& query) {
    auto hits = QueryRelevant(query, 3);
    std::wstring ctx;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!deadlines_.empty()) {
            ctx += L"Upcoming deadlines:\n";
            int n = 0;
            for (const auto& d : deadlines_) {
                if (d.done) continue;
                ctx += L"- " + d.dateIso + L" | " + d.course + L": " + d.title + L"\n";
                if (++n >= 6) break;
            }
        }
    }
    if (!hits.empty()) {
        ctx += L"Relevant local files:\n";
        for (const auto& d : hits) {
            ctx += L"[" + d.name + L"] " + d.text.substr(0, std::min<size_t>(d.text.size(), 900)) + L"\n";
        }
    }
    return ctx;
}
