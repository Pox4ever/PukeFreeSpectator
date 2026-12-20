// The per-user folder for settings and logs: %LOCALAPPDATA%\\PukeFreeSpectator.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <string>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace pox {

// Creates the folder under `local` if needed. The project used to be called pox-vr-tools: the first time, settings are
// copied over from the folder of that name, which is left as it is. Empty if the folder can't be made.
inline std::wstring DataDirIn(const std::wstring& local) {
    const std::wstring dir = local + L"\\PukeFreeSpectator";
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
        for (const wchar_t* name : {L"viewer.ini", L"presets.ini", L"disabled-games.txt", L"capture_driver_off"})
            CopyFileW((local + L"\\pox-vr-tools\\" + name).c_str(), (dir + L"\\" + name).c_str(), TRUE);
    } else if (GetLastError() != ERROR_ALREADY_EXISTS) {
        return {};
    }
    return dir;
}

inline std::wstring DataDir() {
    std::wstring local;
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw))) {
        local = raw;
    } else {
        wchar_t env[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", env, MAX_PATH) > 0) local = env;
    }
    CoTaskMemFree(raw);
    return local.empty() ? std::wstring() : DataDirIn(local);
}

}  // namespace pox
