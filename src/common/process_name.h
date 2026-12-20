// The executable name of a process, or empty if it can't be read.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cwctype>
#include <string>

namespace pox {

inline std::wstring ProcessExeNameAsWritten(DWORD pid) {
    if (!pid) return {};
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return {};
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(p, 0, path, &size);
    CloseHandle(p);
    if (!ok) return {};
    std::wstring name = path;
    return name.substr(name.find_last_of(L"\\/") + 1);
}

// The same in lower case ("vrserver.exe"), for comparing.
inline std::wstring ProcessExeName(DWORD pid) {
    std::wstring name = ProcessExeNameAsWritten(pid);
    for (wchar_t& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name;
}

// Who a frame came from, by the producer's process.
enum class Producer { None, Driver, Compositor, Game };
inline Producer ProducerKind(DWORD pid) {
    if (!pid) return Producer::None;
    const std::wstring name = ProcessExeName(pid);
    if (name == L"vrserver.exe") return Producer::Driver;
    if (name == L"vrcompositor.exe") return Producer::Compositor;
    return Producer::Game;  // the OpenXR layer runs inside the game (or a test host)
}

}  // namespace pox
