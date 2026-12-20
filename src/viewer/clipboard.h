// Plain text on the clipboard.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <string>

#pragma comment(lib, "user32.lib")

namespace pox {

inline bool OpenClipboardPatiently(HWND owner) {
    for (int i = 0; i < 10; ++i) {  // another program may be looking at it just now
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

inline bool CopyText(HWND owner, const std::wstring& text) {
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return false;
    if (void* to = GlobalLock(memory)) {
        memcpy(to, text.c_str(), bytes);
        GlobalUnlock(memory);
    }
    bool ok = false;
    if (OpenClipboardPatiently(owner)) {
        ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);  // the clipboard owns the memory from here
        CloseClipboard();
    }
    if (!ok) GlobalFree(memory);
    return ok;
}

inline std::wstring PasteText(HWND owner) {
    std::wstring text;
    if (!OpenClipboardPatiently(owner)) return text;
    if (HANDLE memory = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* from = static_cast<const wchar_t*>(GlobalLock(memory))) {
            text.assign(from, wcsnlen(from, GlobalSize(memory) / sizeof(wchar_t)));
            GlobalUnlock(memory);
        }
    }
    CloseClipboard();
    return text;
}

}  // namespace pox
