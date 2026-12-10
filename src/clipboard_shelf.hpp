#pragma once
#include "common.hpp"
#include <oleidl.h>
#include <functional>

class ShelfDropTarget final : public IDropTarget {
public:
    using DropCb = std::function<void(const std::vector<std::wstring>&)>;
    using HoverCb = std::function<void(bool entering)>;

    ShelfDropTarget(HoverCb onHover, DropCb onDrop)
        : onHover_(std::move(onHover)), onDrop_(std::move(onDrop)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;

private:
    bool HasFiles(IDataObject* pDataObj);
    ULONG refCount_ = 1;
    HoverCb onHover_;
    DropCb onDrop_;
};

class WorkspaceStore {
public:
    WorkspaceStore();

    void Load();
    void Save();

    // Clipboard
    void OnClipboardChanged(HWND hwnd);
    void CopyTextToClipboard(HWND hwnd, const std::wstring& text);
    void AddClipText(const std::wstring& text);
    bool PasteClipboardImageToShelf(HWND hwnd);
    std::vector<ClipEntry> GetClipboardHistory() const;
    void ClearClipboardHistory();

    // Shelf
    void AddShelfFiles(const std::vector<std::wstring>& paths);
    void RemoveShelfItem(size_t idx);
    void ToggleShelfFavorite(size_t idx);
    void ClearShelf();
    std::vector<ShelfItem> GetShelf() const;
    std::wstring CopyShelfItem(HWND hwnd, size_t idx);
    std::wstring ConvertShelfImage(size_t idx);
    std::wstring ExportShelfImagesToPdf();
    static bool StartShelfFileDrag(const std::wstring& path);

    // Todos & Quick Note
    std::vector<TodoItem> GetTodos() const;
    void AddTodo(const std::wstring& text);
    void ToggleTodo(size_t idx);
    void DeleteTodo(size_t idx);
    std::wstring GetQuickNote() const;
    void SetQuickNote(const std::wstring& note);

    // Settings
    AppSettings GetSettings() const;
    void UpdateSettings(const AppSettings& s);

    // Shelf categories & search & cleanup
    void SetShelfCategory(size_t idx, int category);
    std::vector<ShelfItem> SearchShelf(const std::wstring& query) const;
    void CleanupShelf(int days);

    // Clipboard favorites & categories & templates
    void ToggleClipFavorite(size_t idx);
    void SetClipCategory(size_t idx, int category);
    void AddClipboardTemplate(const std::wstring& templateText);
    void RemoveClipboardTemplate(size_t idx);

    // QR customization
    void SetQRColors(uint32_t darkColor, uint32_t lightColor);

    // Bulk download
    std::wstring ExportShelfAsZip() const;

    // Rich text clipboard
    void AddRichClipText(const std::wstring& text, const std::wstring& htmlContent);

    // Quick actions
    void AddQuickAction(const std::wstring& command);
    void RemoveQuickAction(size_t idx);

private:
    std::wstring statePath_;
    std::wstring shelfDir_;
    mutable std::mutex mu_;
    std::vector<ClipEntry> clips_;
    std::vector<ShelfItem> shelf_;
    std::vector<TodoItem> todos_;
    std::wstring quickNote_;
    AppSettings settings_;
    uint64_t nextClipId_ = 1;
    bool suppressNextClipboard_ = false;
};
