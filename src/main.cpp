#include "app.hpp"
#include <shellapi.h>
#include <string>
#include <filesystem>

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\FluidicIslandSingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    HRESULT hr = OleInitialize(nullptr);
    FluidicIslandApp app;

    // Parse command line for --add-to-shelf
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(lpCmdLine, &argc);
    bool addToShelf = false;
    std::wstring fileToAdd;

    for (int i = 0; i < argc; ++i) {
        if (wcscmp(argv[i], L"--add-to-shelf") == 0 && i + 1 < argc) {
            addToShelf = true;
            fileToAdd = argv[i + 1];
        }
    }
    LocalFree(argv);

    int code = 0;
    if (app.Init(hInst)) {
        if (addToShelf && !fileToAdd.empty()) {
            app.AddShelfFile(fileToAdd);
        }
        code = app.Run();
    }
    if (SUCCEEDED(hr)) OleUninitialize();
    if (mutex) CloseHandle(mutex);
    return code;
}
