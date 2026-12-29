#include "clipboard_shelf.hpp"
#include <fstream>
#include <sstream>

namespace {

bool IsImageExt(const std::wstring& path) {
    auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) c = towlower(c);
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp" || ext == L".bmp" || ext == L".gif";
}

std::wstring BaseName(const std::wstring& path) {
    auto p = path.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? path : path.substr(p + 1);
}

uint64_t FileSize64(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

std::wstring NowHHMM() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int h12 = st.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t buf[16];
    swprintf_s(buf, L"%d:%02d %s", h12, st.wMinute, (st.wHour >= 12) ? L"PM" : L"AM");
    return buf;
}

std::wstring MakePreview(const std::wstring& s) {
    std::wstring out;
    out.reserve(std::min<size_t>(s.size(), 90));
    bool prevSpace = false;
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t' || c == L' ') {
            if (!prevSpace && !out.empty()) out += L' ';
            prevSpace = true;
        } else {
            out += c;
            prevSpace = false;
        }
        if (out.size() >= 84) {
            out += L"...";
            break;
        }
    }
    return out;
}

bool LooksLikeUrl(const std::wstring& s) {
    return s.rfind(L"http://", 0) == 0 || s.rfind(L"https://", 0) == 0;
}

// Simple line-based UTF-8 key=value serializer inside state.ini for rock-solid zero-dependency persistence
std::string EscapeLine(const std::wstring& w) {
    std::string u = WideToUtf8(w);
    std::string out;
    out.reserve(u.size() + 8);
    for (unsigned char c : u) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += static_cast<char>(c);
    }
    return out;
}

std::wstring UnescapeLine(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            if (n == 'n') out += '\n';
            else if (n == 'r') out += '\r';
            else if (n == 't') out += '\t';
            else out += n;
        } else {
            out += s[i];
        }
    }
    return Utf8ToWide(out);
}

} // namespace

// --- ShelfDropTarget ---

HRESULT STDMETHODCALLTYPE ShelfDropTarget::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
        *ppv = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE ShelfDropTarget::AddRef() { return InterlockedIncrement(&refCount_); }
ULONG STDMETHODCALLTYPE ShelfDropTarget::Release() {
    ULONG r = InterlockedDecrement(&refCount_);
    if (r == 0) delete this;
    return r;
}

bool ShelfDropTarget::HasFiles(IDataObject* pDataObj) {
    if (!pDataObj) return false;
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    return pDataObj->QueryGetData(&fmt) == S_OK;
}

HRESULT STDMETHODCALLTYPE ShelfDropTarget::DragEnter(IDataObject* pDataObj, DWORD, POINTL, DWORD* pdwEffect) {
    if (HasFiles(pDataObj)) {
        *pdwEffect = DROPEFFECT_COPY;
        if (onHover_) onHover_(true);
    } else {
        *pdwEffect = DROPEFFECT_NONE;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ShelfDropTarget::DragOver(DWORD, POINTL, DWORD* pdwEffect) {
    *pdwEffect = DROPEFFECT_COPY;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ShelfDropTarget::DragLeave() {
    if (onHover_) onHover_(false);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ShelfDropTarget::Drop(IDataObject* pDataObj, DWORD, POINTL, DWORD* pdwEffect) {
    if (onHover_) onHover_(false);
    *pdwEffect = DROPEFFECT_NONE;
    if (!pDataObj) return S_OK;
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (SUCCEEDED(pDataObj->GetData(&fmt, &stg)) && stg.hGlobal) {
        HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
        if (hDrop) {
            UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> files;
            for (UINT i = 0; i < count; i++) {
                UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                std::wstring path(len, L'\0');
                DragQueryFileW(hDrop, i, path.data(), len + 1);
                files.push_back(std::move(path));
            }
            GlobalUnlock(stg.hGlobal);
            if (!files.empty() && onDrop_) {
                onDrop_(files);
                *pdwEffect = DROPEFFECT_COPY;
            }
        }
        ReleaseStgMedium(&stg);
    }
    return S_OK;
}

// --- WorkspaceStore ---

WorkspaceStore::WorkspaceStore() {
    std::wstring dir = GetDataDir();
    statePath_ = dir + L"\\workspace.dat";
    shelfDir_ = dir + L"\\shelf";
    CreateDirectoryW(shelfDir_.c_str(), nullptr);
    Load();
    if (todos_.empty()) {
        todos_.push_back({L"Press Ctrl+Alt+Space or hover top edge", false});
        todos_.push_back({L"Scroll pill for volume; drag files onto Shelf", false});
    }
    if (quickNote_.empty()) {
        quickNote_ = L"Quick scratchpad — click Edit or Paste from Clipboard.";
    }
}

void WorkspaceStore::Load() {
    std::lock_guard<std::mutex> lk(mu_);
    std::ifstream in(WideToUtf8(statePath_), std::ios::binary);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("theme=", 0) == 0) settings_.themeIndex = std::clamp(atoi(line.c_str() + 6), 0, 10);
        else if (line.rfind("docked=", 0) == 0) settings_.dockedNotch = (line.substr(7) != "0");
        else if (line.rfind("autostart=", 0) == 0) settings_.launchAtLogin = (line.substr(10) == "1");
        else if (line.rfind("fsmode=", 0) == 0) settings_.fsMode = std::clamp(atoi(line.c_str() + 7), 0, 2);
        else if (line.rfind("hidefs=", 0) == 0) settings_.fsMode = (line.substr(7) == "1") ? 0 : 2;
        else if (line.rfind("hover=", 0) == 0) settings_.autoExpandOnHover = (line.substr(6) == "1");
        else if (line.rfind("compact=", 0) == 0) settings_.compactPill = (line.substr(8) == "1");
        else if (line.rfind("wallsync=", 0) == 0) settings_.wallpaperSync = (line.substr(9) != "0");
        else if (line.rfind("pos=", 0) == 0) settings_.posMode = std::clamp(atoi(line.c_str() + 4), 0, 6);
        else if (line.rfind("mon=", 0) == 0) settings_.monitorIndex = std::max(0, atoi(line.c_str() + 4));
        else if (line.rfind("note=", 0) == 0) quickNote_ = UnescapeLine(line.substr(5));
        else if (line.rfind("todo0=", 0) == 0) todos_.push_back({UnescapeLine(line.substr(6)), false});
        else if (line.rfind("todo1=", 0) == 0) todos_.push_back({UnescapeLine(line.substr(6)), true});
        else if (line.rfind("shelf=", 0) == 0) {
            std::wstring p = UnescapeLine(line.substr(6));
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                shelf_.push_back({p, BaseName(p), static_cast<bool>(IsImageExt(p)), false, FileSize64(p)});
            }
        }
        else if (line.rfind("custacc=", 0) == 0) settings_.customAccentColor = static_cast<uint32_t>(strtoul(line.c_str() + 8, nullptr, 16));
        else if (line.rfind("usecust=", 0) == 0) settings_.useCustomAccent = (line.substr(8) == "1");
        else if (line.rfind("preset=", 0) == 0) settings_.presetTheme = std::max(-1, atoi(line.c_str() + 7));
        else if (line.rfind("pospreset=", 0) == 0) settings_.posPreset = std::clamp(atoi(line.c_str() + 10), 0, 6);
        else if (line.rfind("tooltips=", 0) == 0) settings_.showHoverTooltips = (line.substr(9) == "1");
        else if (line.rfind("pressfb=", 0) == 0) settings_.enablePressFeedback = (line.substr(8) == "1");
        else if (line.rfind("smoothcol=", 0) == 0) settings_.smoothColorTransitions = (line.substr(10) == "1");
        else if (line.rfind("coltrans=", 0) == 0) settings_.colorTransitionMs = std::max(50.0f, static_cast<float>(atof(line.c_str() + 9)));
        else if (line.rfind("taborder=", 0) == 0) {
            std::string nums = line.substr(9);
            size_t pos = 0;
            while ((pos = nums.find(',')) != std::string::npos) {
                settings_.tabOrder.push_back(atoi(nums.substr(0, pos).c_str()));
                nums.erase(0, pos + 1);
            }
            if (!nums.empty()) settings_.tabOrder.push_back(atoi(nums.c_str()));
        }
        else if (line.rfind("shelfcat=", 0) == 0) settings_.shelfCategoryMode = std::clamp(atoi(line.c_str() + 9), 0, 6);
        else if (line.rfind("shelfclean=", 0) == 0) settings_.shelfCleanupDays = std::max(0, atoi(line.c_str() + 11));
        else if (line.rfind("clipfav=", 0) == 0) settings_.clipFavoritesEnabled = (line.substr(8) == "1");
        else if (line.rfind("clipcat=", 0) == 0) settings_.clipboardCategoryFilter = std::clamp(atoi(line.c_str() + 8), 0, 4);
        else if (line.rfind("cliptmpl=", 0) == 0) settings_.clipboardTemplates.push_back(UnescapeLine(line.substr(9)));
        else if (line.rfind("qrtheme=", 0) == 0) settings_.qrUseThemeColors = (line.substr(8) == "1");
        else if (line.rfind("qrdark=", 0) == 0) settings_.qrDarkColor = static_cast<uint32_t>(strtoul(line.c_str() + 7, nullptr, 16));
        else if (line.rfind("qrlight=", 0) == 0) settings_.qrLightColor = static_cast<uint32_t>(strtoul(line.c_str() + 8, nullptr, 16));
        else if (line.rfind("bulkdl=", 0) == 0) settings_.enableBulkDownload = (line.substr(7) == "1");
        else if (line.rfind("richclip=", 0) == 0) settings_.richTextClipboard = (line.substr(9) == "1");
        else if (line.rfind("quickact=", 0) == 0) settings_.quickActionCommands.push_back(UnescapeLine(line.substr(9)));
        else if (line.rfind("applauncher=", 0) == 0) settings_.enableAppLauncher = (line.substr(12) == "1");
        else if (line.rfind("lowmem=", 0) == 0) settings_.lowMemoryMode = (line.substr(7) == "1");
        else if (line.rfind("pulsemusic=", 0) == 0) settings_.pulseToMusic = (line.substr(11) == "1");
        else if (line.rfind("pulsesens=", 0) == 0) settings_.pulseSensitivity = std::max(0.1f, static_cast<float>(atof(line.c_str() + 10)));
        else if (line.rfind("volviz=", 0) == 0) settings_.volumeVisualization = (line.substr(7) == "1");
        else if (line.rfind("tabtrans=", 0) == 0) settings_.tabTransitionType = std::clamp(atoi(line.c_str() + 9), 0, 3);
        else if (line.rfind("tabtransms=", 0) == 0) settings_.tabTransitionMs = std::max(50.0f, static_cast<float>(atof(line.c_str() + 11)));
        else if (line.rfind("entrance=", 0) == 0) settings_.entranceAnimation = (line.substr(9) == "1");
        else if (line.rfind("exitanim=", 0) == 0) settings_.exitAnimation = (line.substr(9) == "1");
        else if (line.rfind("entrms=", 0) == 0) settings_.entranceMs = std::max(50.0f, static_cast<float>(atof(line.c_str() + 7)));
        else if (line.rfind("exitms=", 0) == 0) settings_.exitMs = std::max(50.0f, static_cast<float>(atof(line.c_str() + 7)));
        else if (line.rfind("texcache=", 0) == 0) settings_.textureCaching = (line.substr(9) == "1");
        else if (line.rfind("smartredraw=", 0) == 0) settings_.smartRedraw = (line.substr(12) == "1");
        else if (line.rfind("notif=", 0) == 0) settings_.enableNotifications = (line.substr(6) == "1");
        else if (line.rfind("notiffilt=", 0) == 0) settings_.notifAppFilters = (line.substr(10) == "1");
        else if (line.rfind("quickreply=", 0) == 0) settings_.quickReplyEnabled = (line.substr(11) == "1");
        else if (line.rfind("notifgrp=", 0) == 0) settings_.notifGrouping = (line.substr(9) == "1");
        else if (line.rfind("notifbadge=", 0) == 0) settings_.notifBadge = (line.substr(11) == "1");
        else if (line.rfind("notifprev=", 0) == 0) settings_.notifPreview = (line.substr(10) == "1");
        else if (line.rfind("notifsnd=", 0) == 0) settings_.notifSound = (line.substr(9) == "1");
        else if (line.rfind("notifvol=", 0) == 0) settings_.notifSoundVolume = std::clamp(static_cast<float>(atof(line.c_str() + 9)), 0.0f, 1.0f);
        else if (line.rfind("volpill=", 0) == 0) settings_.volumeSliderInPill = (line.substr(8) == "1");
        else if (line.rfind("acrylic=", 0) == 0) settings_.enableAcrylic = (line.substr(8) == "1");
        else if (line.rfind("acrylopa=", 0) == 0) settings_.acrylicOpacity = std::clamp(static_cast<float>(atof(line.c_str() + 9)), 0.1f, 1.0f);
        else if (line.rfind("deskicons=", 0) == 0) settings_.showDesktopIcons = (line.substr(10) == "1");
        else if (line.rfind("ctxmenu=", 0) == 0) settings_.contextMenuAddToShelf = (line.substr(8) == "1");
        else if (line.rfind("screenshot2shelf=", 0) == 0) settings_.screenshotAddToShelf = (line.substr(15) == "1");
        else if (line.rfind("stealth=", 0) == 0) settings_.stealthMode = (line.substr(8) == "1");
        else if (line.rfind("clickthru=", 0) == 0) settings_.clickThrough = (line.substr(10) == "1");
        else if (line.rfind("stealthopa=", 0) == 0) settings_.stealthOpacity = std::clamp(static_cast<float>(atof(line.c_str() + 11)), 0.30f, 1.0f);
        else if (line.rfind("copilotprof=", 0) == 0) settings_.copilotProfile = std::clamp(atoi(line.c_str() + 12), 0, 5);
    }
}

void WorkspaceStore::Save() {
    std::lock_guard<std::mutex> lk(mu_);
    std::ofstream out(WideToUtf8(statePath_), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return;
    out << "theme=" << settings_.themeIndex << "\n";
    out << "docked=" << (settings_.dockedNotch ? "1" : "0") << "\n";
    out << "autostart=" << (settings_.launchAtLogin ? "1" : "0") << "\n";
    out << "fsmode=" << settings_.fsMode << "\n";
    out << "hover=" << (settings_.autoExpandOnHover ? "1" : "0") << "\n";
    out << "compact=" << (settings_.compactPill ? "1" : "0") << "\n";
    out << "wallsync=" << (settings_.wallpaperSync ? "1" : "0") << "\n";
    out << "pos=" << settings_.posMode << "\n";
    out << "mon=" << settings_.monitorIndex << "\n";
    out << "note=" << EscapeLine(quickNote_) << "\n";
    for (const auto& t : todos_) {
        out << (t.done ? "todo1=" : "todo0=") << EscapeLine(t.text) << "\n";
    }
    for (const auto& s : shelf_) {
        out << "shelf=" << EscapeLine(s.path) << "\n";
    }
    // New settings
    out << "custacc=" << std::hex << std::uppercase << settings_.customAccentColor << std::dec << std::nouppercase << "\n";
    out << "usecust=" << (settings_.useCustomAccent ? "1" : "0") << "\n";
    out << "preset=" << settings_.presetTheme << "\n";
    out << "pospreset=" << settings_.posPreset << "\n";
    out << "tooltips=" << (settings_.showHoverTooltips ? "1" : "0") << "\n";
    out << "pressfb=" << (settings_.enablePressFeedback ? "1" : "0") << "\n";
    out << "smoothcol=" << (settings_.smoothColorTransitions ? "1" : "0") << "\n";
    out << "coltrans=" << settings_.colorTransitionMs << "\n";
    if (!settings_.tabOrder.empty()) {
        out << "taborder=";
        for (size_t i = 0; i < settings_.tabOrder.size(); ++i) {
            if (i) out << ",";
            out << settings_.tabOrder[i];
        }
        out << "\n";
    }
    out << "shelfcat=" << settings_.shelfCategoryMode << "\n";
    out << "shelfclean=" << settings_.shelfCleanupDays << "\n";
    out << "clipfav=" << (settings_.clipFavoritesEnabled ? "1" : "0") << "\n";
    out << "clipcat=" << settings_.clipboardCategoryFilter << "\n";
    for (const auto& tmpl : settings_.clipboardTemplates) {
        out << "cliptmpl=" << EscapeLine(tmpl) << "\n";
    }
    out << "qrtheme=" << (settings_.qrUseThemeColors ? "1" : "0") << "\n";
    out << "qrdark=" << std::hex << std::uppercase << settings_.qrDarkColor << std::dec << std::nouppercase << "\n";
    out << "qrlight=" << std::hex << std::uppercase << settings_.qrLightColor << std::dec << std::nouppercase << "\n";
    out << "bulkdl=" << (settings_.enableBulkDownload ? "1" : "0") << "\n";
    out << "richclip=" << (settings_.richTextClipboard ? "1" : "0") << "\n";
    for (const auto& cmd : settings_.quickActionCommands) {
        out << "quickact=" << EscapeLine(cmd) << "\n";
    }
    out << "applauncher=" << (settings_.enableAppLauncher ? "1" : "0") << "\n";
    out << "lowmem=" << (settings_.lowMemoryMode ? "1" : "0") << "\n";
    out << "pulsemusic=" << (settings_.pulseToMusic ? "1" : "0") << "\n";
    out << "pulsesens=" << settings_.pulseSensitivity << "\n";
    out << "volviz=" << (settings_.volumeVisualization ? "1" : "0") << "\n";
    out << "tabtrans=" << settings_.tabTransitionType << "\n";
    out << "tabtransms=" << settings_.tabTransitionMs << "\n";
    out << "entrance=" << (settings_.entranceAnimation ? "1" : "0") << "\n";
    out << "exitanim=" << (settings_.exitAnimation ? "1" : "0") << "\n";
    out << "entrms=" << settings_.entranceMs << "\n";
    out << "exitms=" << settings_.exitMs << "\n";
    out << "texcache=" << (settings_.textureCaching ? "1" : "0") << "\n";
    out << "smartredraw=" << (settings_.smartRedraw ? "1" : "0") << "\n";
    out << "notif=" << (settings_.enableNotifications ? "1" : "0") << "\n";
    out << "notiffilt=" << (settings_.notifAppFilters ? "1" : "0") << "\n";
    out << "quickreply=" << (settings_.quickReplyEnabled ? "1" : "0") << "\n";
    out << "notifgrp=" << (settings_.notifGrouping ? "1" : "0") << "\n";
    out << "notifbadge=" << (settings_.notifBadge ? "1" : "0") << "\n";
    out << "notifprev=" << (settings_.notifPreview ? "1" : "0") << "\n";
    out << "notifsnd=" << (settings_.notifSound ? "1" : "0") << "\n";
    out << "notifvol=" << settings_.notifSoundVolume << "\n";
    out << "volpill=" << (settings_.volumeSliderInPill ? "1" : "0") << "\n";
    out << "acrylic=" << (settings_.enableAcrylic ? "1" : "0") << "\n";
    out << "acrylopa=" << settings_.acrylicOpacity << "\n";
    out << "deskicons=" << (settings_.showDesktopIcons ? "1" : "0") << "\n";
    out << "ctxmenu=" << (settings_.contextMenuAddToShelf ? "1" : "0") << "\n";
    out << "screenshot2shelf=" << (settings_.screenshotAddToShelf ? "1" : "0") << "\n";
    out << "stealth=" << (settings_.stealthMode ? "1" : "0") << "\n";
    out << "clickthru=" << (settings_.clickThrough ? "1" : "0") << "\n";
    out << "stealthopa=" << settings_.stealthOpacity << "\n";
    out << "copilotprof=" << settings_.copilotProfile << "\n";
}

void WorkspaceStore::OnClipboardChanged(HWND hwnd) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (suppressNextClipboard_) {
            suppressNextClipboard_ = false;
            return;
        }
    }
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return;
    if (!OpenClipboard(hwnd)) return;
    std::wstring text;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            text = p;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();

    if (text.empty()) return;
    AddClipText(text);
}

void WorkspaceStore::AddClipText(const std::wstring& inputText) {
    if (inputText.empty()) return;
    std::wstring text = inputText;
    // Ignore huge multi-MB clipboard blobs in history to keep memory tiny
    if (text.size() > 8192) text.resize(8192);

    {
        std::lock_guard<std::mutex> lk(mu_);
        clips_.erase(std::remove_if(clips_.begin(), clips_.end(), [&](const ClipEntry& e) {
            return e.text == text;
        }), clips_.end());
        ClipEntry entry;
        entry.text = text;
        entry.preview = MakePreview(text);
        entry.timestamp = NowHHMM();
        entry.isUrl = LooksLikeUrl(text);
        entry.id = nextClipId_++;
        entry.isFavorite = false;
        entry.category = entry.isUrl ? 2 : 1; // 1=Text, 2=URL
        entry.richText = false;
        clips_.insert(clips_.begin(), std::move(entry));
        if (clips_.size() > 20) clips_.resize(20);
    }
    Save();
}

void WorkspaceStore::CopyTextToClipboard(HWND hwnd, const std::wstring& text) {
    if (text.empty()) return;
    if (!OpenClipboard(hwnd)) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        suppressNextClipboard_ = true;
    }
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        if (void* dst = GlobalLock(hg)) {
            memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

bool WorkspaceStore::PasteClipboardImageToShelf(HWND hwnd) {
    if (!IsClipboardFormatAvailable(CF_DIB) && !IsClipboardFormatAvailable(CF_BITMAP)) return false;
    if (!OpenClipboard(hwnd)) return false;
    HBITMAP hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
    if (!hBmp) {
        CloseClipboard();
        return false;
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put())))) {
        CloseClipboard();
        return false;
    }
    ComPtr<IWICBitmap> wicBmp;
    HRESULT hr = wic->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapIgnoreAlpha, wicBmp.Put());
    CloseClipboard();
    if (FAILED(hr) || !wicBmp) return false;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fn[64];
    swprintf_s(fn, L"clip_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring outPath = shelfDir_ + L"\\" + fn;

    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(stream.Put())) ||
        FAILED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.Put())) ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.Put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->WriteSource(wicBmp.Get(), nullptr)) ||
        FAILED(frame->Commit()) ||
        FAILED(enc->Commit())) {
        return false;
    }

    AddShelfFiles({outPath});
    return true;
}

std::vector<ClipEntry> WorkspaceStore::GetClipboardHistory() const {
    std::lock_guard<std::mutex> lk(mu_);
    return clips_;
}

void WorkspaceStore::ClearClipboardHistory() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        clips_.clear();
    }
    Save();
}

void WorkspaceStore::AddShelfFiles(const std::vector<std::wstring>& paths) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& p : paths) {
            bool exists = false;
            for (const auto& s : shelf_) {
                if (_wcsicmp(s.path.c_str(), p.c_str()) == 0) { exists = true; break; }
            }
            if (!exists) {
                shelf_.insert(shelf_.begin(), {p, BaseName(p), static_cast<bool>(IsImageExt(p)), false, FileSize64(p)});
            }
        }
        if (shelf_.size() > 16) shelf_.resize(16);
    }
    Save();
}

void WorkspaceStore::RemoveShelfItem(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < shelf_.size()) shelf_.erase(shelf_.begin() + idx);
    }
    Save();
}

void WorkspaceStore::ToggleShelfFavorite(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < shelf_.size()) shelf_[idx].isFavorite = !shelf_[idx].isFavorite;
    }
    Save();
}

void WorkspaceStore::ClearShelf() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        shelf_.clear();
    }
    Save();
}

std::vector<ShelfItem> WorkspaceStore::GetShelf() const {
    std::lock_guard<std::mutex> lk(mu_);
    return shelf_;
}

// Shelf categories
void WorkspaceStore::SetShelfCategory(size_t idx, int category) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < shelf_.size()) {
            shelf_[idx].category = category;
        }
    }
    Save();
}

// Shelf search
std::vector<ShelfItem> WorkspaceStore::SearchShelf(const std::wstring& query) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<ShelfItem> results;
    std::wstring lowerQuery = query;
    for (auto& c : lowerQuery) c = towlower(c);
    for (const auto& item : shelf_) {
        std::wstring lowerName = item.name;
        for (auto& c : lowerName) c = towlower(c);
        if (lowerName.find(lowerQuery) != std::wstring::npos) {
            results.push_back(item);
        }
    }
    return results;
}

// Shelf cleanup - remove items older than N days
void WorkspaceStore::CleanupShelf(int days) {
    if (days <= 0) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto cutoff = std::chrono::steady_clock::now() - std::chrono::hours(24 * days);
        shelf_.erase(std::remove_if(shelf_.begin(), shelf_.end(), [&](const ShelfItem& item) {
            return item.addedTime < cutoff;
        }), shelf_.end());
    }
    Save();
}

// Clipboard favorites
void WorkspaceStore::ToggleClipFavorite(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < clips_.size()) {
            clips_[idx].isFavorite = !clips_[idx].isFavorite;
        }
    }
    Save();
}

// Clipboard categories
void WorkspaceStore::SetClipCategory(size_t idx, int category) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < clips_.size()) {
            clips_[idx].category = category;
        }
    }
    Save();
}

// Clipboard templates
void WorkspaceStore::AddClipboardTemplate(const std::wstring& templateText) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        settings_.clipboardTemplates.push_back(templateText);
    }
    Save();
}

void WorkspaceStore::RemoveClipboardTemplate(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < settings_.clipboardTemplates.size()) {
            settings_.clipboardTemplates.erase(settings_.clipboardTemplates.begin() + idx);
        }
    }
    Save();
}

// QR customization
void WorkspaceStore::SetQRColors(uint32_t darkColor, uint32_t lightColor) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        settings_.qrDarkColor = darkColor;
        settings_.qrLightColor = lightColor;
    }
    Save();
}

// Bulk download - export shelf files as ZIP
std::wstring WorkspaceStore::ExportShelfAsZip() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (shelf_.empty()) return L"";

    // Create a simple archive format (we'll just return the folder path for now)
    // In a full implementation, this would create a ZIP file
    return shelfDir_;
}

// Rich text clipboard
void WorkspaceStore::AddRichClipText(const std::wstring& text, const std::wstring& htmlContent) {
    if (text.empty()) return;

    {
        std::lock_guard<std::mutex> lk(mu_);
        clips_.erase(std::remove_if(clips_.begin(), clips_.end(), [&](const ClipEntry& e) {
            return e.text == text;
        }), clips_.end());

        ClipEntry entry;
        entry.text = text;
        entry.preview = MakePreview(text);
        entry.timestamp = NowHHMM();
        entry.isUrl = LooksLikeUrl(text);
        entry.id = nextClipId_++;
        entry.isFavorite = false;
        entry.category = entry.isUrl ? 2 : 1;
        entry.richText = true;
        entry.htmlContent = htmlContent;

        clips_.insert(clips_.begin(), std::move(entry));
        if (clips_.size() > 20) clips_.resize(20);
    }
    Save();
}

// Quick actions
void WorkspaceStore::AddQuickAction(const std::wstring& command) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        settings_.quickActionCommands.push_back(command);
    }
    Save();
}

void WorkspaceStore::RemoveQuickAction(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < settings_.quickActionCommands.size()) {
            settings_.quickActionCommands.erase(settings_.quickActionCommands.begin() + idx);
        }
    }
    Save();
}

std::vector<TodoItem> WorkspaceStore::GetTodos() const {
    std::lock_guard<std::mutex> lk(mu_);
    return todos_;
}

void WorkspaceStore::AddTodo(const std::wstring& text) {
    if (text.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        todos_.insert(todos_.begin(), {text, false});
        if (todos_.size() > 12) todos_.resize(12);
    }
    Save();
}

void WorkspaceStore::ToggleTodo(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < todos_.size()) todos_[idx].done = !todos_[idx].done;
    }
    Save();
}

void WorkspaceStore::DeleteTodo(size_t idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx < todos_.size()) todos_.erase(todos_.begin() + idx);
    }
    Save();
}

std::wstring WorkspaceStore::GetQuickNote() const {
    std::lock_guard<std::mutex> lk(mu_);
    return quickNote_;
}

void WorkspaceStore::SetQuickNote(const std::wstring& note) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        quickNote_ = note;
    }
    Save();
}

AppSettings WorkspaceStore::GetSettings() const {
    std::lock_guard<std::mutex> lk(mu_);
    return settings_;
}

void WorkspaceStore::UpdateSettings(const AppSettings& s) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        settings_ = s;
    }
    Save();
}

namespace {

class FileEnumFormatEtc final : public IEnumFORMATETC {
public:
    FileEnumFormatEtc() : fmt_{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL} {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) { *ppv = static_cast<IEnumFORMATETC*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Next(ULONG celt, FORMATETC* rgelt, ULONG* pceltFetched) override {
        if (!rgelt) return E_POINTER;
        ULONG fetched = 0;
        if (idx_ == 0 && celt > 0) {
            rgelt[0] = fmt_;
            idx_ = 1;
            fetched = 1;
        }
        if (pceltFetched) *pceltFetched = fetched;
        return (fetched == celt) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override { idx_ = std::min<ULONG>(1, idx_ + celt); return (idx_ < 1) ? S_OK : S_FALSE; }
    HRESULT STDMETHODCALLTYPE Reset() override { idx_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        auto* c = new FileEnumFormatEtc();
        c->idx_ = idx_;
        *ppEnum = c;
        return S_OK;
    }
private:
    ULONG ref_ = 1;
    ULONG idx_ = 0;
    FORMATETC fmt_{};
};

class FileDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) { *ppv = static_cast<IDropSource*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) return DRAGDROP_S_CANCEL;
        if (!(grfKeyState & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
private:
    ULONG ref_ = 1;
};

class FileDataObject final : public IDataObject {
public:
    explicit FileDataObject(std::wstring path) : path_(std::move(path)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) { *ppv = static_cast<IDataObject*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* pfe, STGMEDIUM* pmed) override {
        if (!pfe || !pmed) return E_INVALIDARG;
        if (pfe->cfFormat != CF_HDROP || !(pfe->tymed & TYMED_HGLOBAL)) return DV_E_FORMATETC;
        size_t bytes = sizeof(DROPFILES) + (path_.size() + 2) * sizeof(wchar_t);
        HGLOBAL hg = GlobalAlloc(GHND | GMEM_SHARE, bytes);
        if (!hg) return E_OUTOFMEMORY;
        auto* df = static_cast<DROPFILES*>(GlobalLock(hg));
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
        memcpy(dst, path_.c_str(), (path_.size() + 1) * sizeof(wchar_t));
        dst[path_.size() + 1] = L'\0';
        GlobalUnlock(hg);
        pmed->tymed = TYMED_HGLOBAL;
        pmed->hGlobal = hg;
        pmed->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* pfe) override {
        if (!pfe) return E_INVALIDARG;
        return (pfe->cfFormat == CF_HDROP && (pfe->tymed & TYMED_HGLOBAL)) ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        if (dwDirection == DATADIR_GET) { *ppEnum = new FileEnumFormatEtc(); return S_OK; }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
private:
    ULONG ref_ = 1;
    std::wstring path_;
};

} // namespace

bool WorkspaceStore::StartShelfFileDrag(const std::wstring& path) {
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    auto* dataObj = new FileDataObject(path);
    auto* dropSrc = new FileDropSource();
    DWORD effect = DROPEFFECT_NONE;
    HRESULT hr = DoDragDrop(dataObj, dropSrc, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
    dropSrc->Release();
    dataObj->Release();
    return SUCCEEDED(hr);
}

std::wstring WorkspaceStore::CopyShelfItem(HWND hwnd, size_t idx) {
    ShelfItem item;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= shelf_.size()) return {};
        item = shelf_[idx];
    }
    if (!item.isImage) {
        CopyTextToClipboard(hwnd, item.path);
        return L"Path copied";
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put())))) {
        CopyTextToClipboard(hwnd, item.path);
        return L"Path copied";
    }
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    UINT w = 0, h = 0;
    if (FAILED(wic->CreateDecoderFromFilename(item.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.Put())) ||
        FAILED(dec->GetFrame(0, frame.Put())) ||
        FAILED(wic->CreateFormatConverter(conv.Put())) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
        FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) {
        CopyTextToClipboard(hwnd, item.path);
        return L"Path copied";
    }

    UINT stride = ((w * 3 + 3) & ~3u);
    std::vector<uint8_t> topDown(stride * h);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(topDown.size()), topDown.data()))) {
        CopyTextToClipboard(hwnd, item.path);
        return L"Path copied";
    }

    size_t dibBytes = sizeof(BITMAPINFOHEADER) + stride * h;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, dibBytes);
    if (!hg) return L"Memory error";
    auto* hdr = static_cast<BITMAPINFOHEADER*>(GlobalLock(hg));
    memset(hdr, 0, sizeof(BITMAPINFOHEADER));
    hdr->biSize = sizeof(BITMAPINFOHEADER);
    hdr->biWidth = static_cast<LONG>(w);
    hdr->biHeight = static_cast<LONG>(h); // bottom-up DIB for max clipboard compatibility
    hdr->biPlanes = 1;
    hdr->biBitCount = 24;
    hdr->biCompression = BI_RGB;
    hdr->biSizeImage = static_cast<DWORD>(stride * h);
    uint8_t* dst = reinterpret_cast<uint8_t*>(hdr) + sizeof(BITMAPINFOHEADER);
    for (UINT y = 0; y < h; y++) {
        memcpy(dst + y * stride, topDown.data() + (h - 1 - y) * stride, stride);
    }
    GlobalUnlock(hg);

    {
        std::lock_guard<std::mutex> lk(mu_);
        suppressNextClipboard_ = true;
    }
    if (!OpenClipboard(hwnd)) {
        GlobalFree(hg);
        return L"Clipboard busy";
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, hg)) GlobalFree(hg);
    CloseClipboard();
    return L"Image copied!";
}

std::wstring WorkspaceStore::ConvertShelfImage(size_t idx) {
    ShelfItem item;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (idx >= shelf_.size() || !shelf_[idx].isImage) return {};
        item = shelf_[idx];
    }

    auto dot = item.path.find_last_of(L'.');
    std::wstring ext = (dot == std::wstring::npos) ? L"" : item.path.substr(dot);
    for (auto& c : ext) c = towlower(c);
    bool toJpg = (ext == L".png");

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put())))) return {};
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromFilename(item.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.Put())) ||
        FAILED(dec->GetFrame(0, frame.Put())) ||
        FAILED(wic->CreateFormatConverter(conv.Put())) ||
        FAILED(conv->Initialize(frame.Get(), toJpg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return {};
    }

    std::wstring base = BaseName(item.path);
    auto bdot = base.find_last_of(L'.');
    std::wstring stem = (bdot == std::wstring::npos) ? base : base.substr(0, bdot);
    std::wstring outName = stem + (toJpg ? L".jpg" : L".png");
    std::wstring outPath = shelfDir_ + L"\\" + outName;
    if (_wcsicmp(outPath.c_str(), item.path.c_str()) == 0) {
        outName = stem + L"_conv" + (toJpg ? L".jpg" : L".png");
        outPath = shelfDir_ + L"\\" + outName;
    }

    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fenc;
    if (FAILED(wic->CreateStream(stream.Put())) ||
        FAILED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(toJpg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, enc.Put())) ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(fenc.Put(), nullptr)) ||
        FAILED(fenc->Initialize(nullptr)) ||
        FAILED(fenc->WriteSource(conv.Get(), nullptr)) ||
        FAILED(fenc->Commit()) ||
        FAILED(enc->Commit())) {
        return {};
    }

    AddShelfFiles({outPath});
    return toJpg ? L"Converted to JPG" : L"Converted to PNG";
}

std::wstring WorkspaceStore::ExportShelfImagesToPdf() {
    std::vector<ShelfItem> imgs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& s : shelf_) {
            if (s.isImage) imgs.push_back(s);
        }
    }
    if (imgs.empty()) return {};

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.Put())))) return {};

    struct PdfPageImg { uint32_t w; uint32_t h; std::string jpeg; };
    std::vector<PdfPageImg> pages;
    for (const auto& im : imgs) {
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateDecoderFromFilename(im.path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.Put())) ||
            FAILED(dec->GetFrame(0, frame.Put())) ||
            FAILED(wic->CreateFormatConverter(conv.Put())) ||
            FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            continue;
        }
        UINT pw = 0, ph = 0;
        conv->GetSize(&pw, &ph);
        if (pw == 0 || ph == 0) continue;

        HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, 0);
        ComPtr<IStream> memStream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fenc;
        if (FAILED(CreateStreamOnHGlobal(hg, TRUE, memStream.Put())) ||
            FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.Put())) ||
            FAILED(enc->Initialize(memStream.Get(), WICBitmapEncoderNoCache)) ||
            FAILED(enc->CreateNewFrame(fenc.Put(), nullptr)) ||
            FAILED(fenc->Initialize(nullptr)) ||
            FAILED(fenc->WriteSource(conv.Get(), nullptr)) ||
            FAILED(fenc->Commit()) ||
            FAILED(enc->Commit())) {
            if (!memStream && hg) GlobalFree(hg);
            continue;
        }
        STATSTG st{};
        if (SUCCEEDED(memStream->Stat(&st, STATFLAG_NONAME)) && st.cbSize.QuadPart > 0) {
            HGLOBAL actualHg = nullptr;
            if (SUCCEEDED(GetHGlobalFromStream(memStream.Get(), &actualHg)) && actualHg) {
                if (void* ptr = GlobalLock(actualHg)) {
                    pages.push_back({pw, ph, std::string(static_cast<const char*>(ptr), static_cast<size_t>(st.cbSize.QuadPart))});
                    GlobalUnlock(actualHg);
                }
            }
        }
    }
    if (pages.empty()) return {};

    // Build standard PDF 1.4 with DCTDecode image XObjects
    std::string pdf = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    std::vector<size_t> offsets(1, 0); // 1-based object table
    auto addObj = [&](int num, const std::string& body) {
        if (offsets.size() <= static_cast<size_t>(num)) offsets.resize(num + 1, 0);
        offsets[num] = pdf.size();
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    };

    int nPages = static_cast<int>(pages.size());
    std::string kids = "[";
    for (int i = 0; i < nPages; i++) {
        if (i > 0) kids += " ";
        kids += std::to_string(3 + i * 3) + " 0 R";
    }
    kids += "]";
    addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
    addObj(2, "<< /Type /Pages /Kids " + kids + " /Count " + std::to_string(nPages) + " >>");

    for (int i = 0; i < nPages; i++) {
        int pageObj = 3 + i * 3;
        int imgObj = 4 + i * 3;
        int contObj = 5 + i * 3;
        const auto& pg = pages[i];
        // Normalize page width to 595 pt (A4 width) preserving aspect ratio
        double wPt = 595.0;
        double hPt = wPt * static_cast<double>(pg.h) / static_cast<double>(pg.w);
        char boxBuf[128], cmdBuf[128];
        snprintf(boxBuf, sizeof(boxBuf), "[0 0 %.2f %.2f]", wPt, hPt);
        snprintf(cmdBuf, sizeof(cmdBuf), "q %.2f 0 0 %.2f 0 0 cm /Im0 Do Q\n", wPt, hPt);
        std::string cmdStr(cmdBuf);

        addObj(pageObj, "<< /Type /Page /Parent 2 0 R /MediaBox " + std::string(boxBuf) +
                        " /Resources << /XObject << /Im0 " + std::to_string(imgObj) +
                        " 0 R >> >> /Contents " + std::to_string(contObj) + " 0 R >>");
        addObj(imgObj, "<< /Type /XObject /Subtype /Image /Width " + std::to_string(pg.w) +
                       " /Height " + std::to_string(pg.h) +
                       " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length " +
                       std::to_string(pg.jpeg.size()) + " >>\nstream\n" + pg.jpeg + "\nendstream");
        addObj(contObj, "<< /Length " + std::to_string(cmdStr.size()) + " >>\nstream\n" + cmdStr + "endstream");
    }

    size_t xrefPos = pdf.size();
    int totalObjs = static_cast<int>(offsets.size());
    pdf += "xref\n0 " + std::to_string(totalObjs) + "\n0000000000 65535 f \n";
    for (int i = 1; i < totalObjs; i++) {
        char line[32];
        snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[i]);
        pdf += line;
    }
    pdf += "trailer\n<< /Size " + std::to_string(totalObjs) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xrefPos) + "\n%%EOF\n";

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fn[64];
    swprintf_s(fn, L"shelf_%04d%02d%02d_%02d%02d%02d.pdf", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring outPath = shelfDir_ + L"\\" + fn;
    std::ofstream ofs(WideToUtf8(outPath), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return {};
    ofs.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
    ofs.close();

    AddShelfFiles({outPath});
    return outPath;
}
