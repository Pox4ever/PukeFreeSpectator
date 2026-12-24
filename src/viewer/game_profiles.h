// Settings that can differ per game, and the small .ini files that hold them.
//
// A profile is one file, found by the game's exe name whatever the file itself is called:
//
//   [game]
//   name=Into the Radius 2
//   exe=IntoTheRadius2-Win64-Shipping.exe      (several, separated by commas, if need be)
//   [settings]
//   symmetric=1
//
// It only lists what it changes; everything else stays as in the general settings. Ready-made ones come with the program
// (profiles\ in the project). The player's own are in profiles\ in the settings folder and win over those, line by line.
// The keys are the same as in viewer.ini. Not per game: the main eye, the output size and the capture switches.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

#include "../common/stabilizer.h"

namespace pox {

struct GameLook {
    std::wstring presetName = L"Strong";
    Params custom = PresetParams(Preset::Strong);
    bool keepUpright = false;
    bool symmetric = true;
    bool gammaFix = false;
    bool fillEdges = true;     // blurred mirror image instead of black past the captured picture
    bool bothEyes = true;      // the other eye fills what the main eye can't see
    bool alignSeam = true;     // line the eyes up at the join
    bool undoVignette = true;  // undo a game's own edge darkening (when measured), so the join doesn't show
    bool matchBlur = false;    // blur the other eye at the join as much as a game blurs its eyes' outer parts
};

using IniLines = std::vector<std::pair<std::wstring, std::wstring>>;

struct LookNumber {
    const wchar_t* key;
    float Params::*field;
};
inline constexpr LookNumber kLookNumbers[] = {  // stored in hundredths
    {L"customOutside", &Params::smoothOutside},
    {L"customInside", &Params::smoothInsidePct},
    {L"customDeadZone", &Params::deadZoneDeg},
    {L"customCrop", &Params::cropDeg},
};
struct LookSwitch {
    const wchar_t* key;
    bool GameLook::*field;
};
inline constexpr LookSwitch kLookSwitches[] = {
    {L"keepUpright", &GameLook::keepUpright}, {L"symmetric", &GameLook::symmetric}, {L"gammaFix", &GameLook::gammaFix},
    {L"fillEdges", &GameLook::fillEdges},     {L"bothEyes", &GameLook::bothEyes},   {L"alignSeam", &GameLook::alignSeam},
    {L"undoVignette", &GameLook::undoVignette}, {L"matchBlur", &GameLook::matchBlur},
};

inline int Hundredths(float v) { return static_cast<int>(v * 100.0f + 0.5f); }

// Every per-game setting as it's written to a file, always in the same order.
inline IniLines LookLines(const GameLook& look) {
    IniLines out{{L"presetName", look.presetName}};
    for (const LookNumber& n : kLookNumbers) out.push_back({n.key, std::to_wstring(Hundredths(look.custom.*n.field))});
    for (const LookSwitch& s : kLookSwitches) out.push_back({s.key, look.*s.field ? L"1" : L"0"});
    return out;
}

// The lines of `now` that differ from `before`. Choosing Custom brings its numbers along, so that later changes to the
// general Custom don't reach this game.
inline IniLines ChangedLines(const GameLook& before, const GameLook& now) {
    const IniLines a = LookLines(before), b = LookLines(now);
    const bool choseCustom = a[0].second != b[0].second && b[0].second == L"Custom";
    IniLines out;
    for (size_t i = 0; i < b.size(); ++i)
        if (a[i].second != b[i].second || (choseCustom && i <= std::size(kLookNumbers))) out.push_back(b[i]);
    return out;
}

// How many settings a player would say are different: Custom's sliders only count while both use Custom.
inline int CountChanges(const GameLook& before, const GameLook& now) {
    const IniLines a = LookLines(before), b = LookLines(now);
    const bool sliders = a[0].second == L"Custom" && b[0].second == L"Custom";
    int count = 0;
    for (size_t i = 0; i < b.size(); ++i)
        if (a[i].second != b[i].second && (sliders || i == 0 || i > std::size(kLookNumbers))) ++count;
    return count;
}

// Unknown keys and unreadable numbers are skipped: profiles get edited by hand and shared between versions.
inline void ApplyLines(const IniLines& lines, GameLook* look) {
    for (const auto& [key, value] : lines) {
        if (value.empty()) continue;
        if (_wcsicmp(key.c_str(), L"presetName") == 0) {
            look->presetName = value;
            continue;
        }
        wchar_t* end = nullptr;
        const long number = wcstol(value.c_str(), &end, 10);
        if (end == value.c_str()) continue;
        for (const LookNumber& n : kLookNumbers)
            if (_wcsicmp(key.c_str(), n.key) == 0 && number >= 0 && number <= 10000) look->custom.*n.field = static_cast<float>(number) / 100.0f;
        for (const LookSwitch& s : kLookSwitches)
            if (_wcsicmp(key.c_str(), s.key) == 0) look->*s.field = number != 0;
    }
}

// Windows only keeps accents in an ini file that starts as Unicode, so make it that way before the first write.
inline void MakeUnicodeIni(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        const unsigned char bom[2] = {0xFF, 0xFE};
        fwrite(bom, 1, 2, f);
        fclose(f);
    }
}

// The same for a file that's already there. Without it, a letter that isn't in the PC's own code page is saved as "?".
inline void ConvertToUnicodeIni(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return MakeUnicodeIni(path);
    std::string old;
    char part[4096];
    for (size_t n; (n = fread(part, 1, sizeof(part), f)) > 0;) old.append(part, n);
    fclose(f);
    if (old.size() >= 2 && old[0] == '\xFF' && old[1] == '\xFE') return;
    std::wstring text(old.size(), L'\0');
    text.resize(MultiByteToWideChar(CP_ACP, 0, old.data(), static_cast<int>(old.size()), text.data(), static_cast<int>(text.size())));
    if (text.empty() && !old.empty()) return;
    // Beside it first, so that a crash can't leave half a file.
    const std::wstring fresh = path + L".new";
    if (_wfopen_s(&f, fresh.c_str(), L"wb") != 0 || !f) return;
    const wchar_t bom = 0xFEFF;
    const bool ok = fwrite(&bom, 2, 1, f) == 1 && fwrite(text.data(), 2, text.size(), f) == text.size();
    if (fclose(f) != 0 || !ok || !MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(fresh.c_str());
}

// Takes a profile's text apart. Lines come out as "section.key" in lower case, and value; anything else is skipped.
inline IniLines ParseProfile(const std::wstring& text) {
    const auto trim = [](std::wstring s) {
        while (!s.empty() && iswspace(s.back())) s.pop_back();
        size_t from = 0;
        while (from < s.size() && iswspace(s[from])) ++from;
        return s.substr(from);
    };
    const auto lower = [](std::wstring s) {
        for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
        return s;
    };
    IniLines out;
    std::wstring section;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(L'\n', at), text.size());
        const std::wstring line = trim(text.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
        if (line[0] == L'[') {
            section = lower(trim(line.substr(1, line.find(L']') - 1)));
            continue;
        }
        const size_t equals = line.find(L'=');
        if (equals != std::wstring::npos) out.push_back({section + L"." + lower(trim(line.substr(0, equals))), trim(line.substr(equals + 1))});
    }
    return out;
}

// Not with Windows' ini functions, which garble UTF-8, the encoding files from GitHub have.
inline IniLines ReadProfile(const std::wstring& path) {
    std::string bytes;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return {};
    bytes.resize(64 * 1024);  // far more than a profile needs
    bytes.resize(fread(bytes.data(), 1, bytes.size(), f));
    fclose(f);
    std::wstring text;
    if (bytes.size() >= 2 && bytes[0] == '\xFF' && bytes[1] == '\xFE') {
        text.resize((bytes.size() - 2) / 2);
        memcpy(text.data(), bytes.data() + 2, text.size() * 2);
    } else {
        const size_t skip = bytes.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
        const int size = static_cast<int>(bytes.size() - skip);
        text.resize(MultiByteToWideChar(CP_UTF8, 0, bytes.data() + skip, size, nullptr, 0));
        MultiByteToWideChar(CP_UTF8, 0, bytes.data() + skip, size, text.data(), static_cast<int>(text.size()));
    }
    return ParseProfile(text);
}

// "a.exe, b.exe" as a list.
inline std::vector<std::wstring> SplitNames(const std::wstring& names) {
    std::vector<std::wstring> out;
    for (size_t at = 0; at <= names.size();) {
        const size_t end = std::min(names.find(L',', at), names.size());
        size_t from = at, to = end;
        while (from < to && iswspace(names[from])) ++from;
        while (to > from && iswspace(names[to - 1])) --to;
        if (to > from) out.push_back(names.substr(from, to - from));
        at = end + 1;
    }
    return out;
}
inline bool HasName(const std::vector<std::wstring>& names, const std::wstring& name) {
    return std::any_of(names.begin(), names.end(), [&](const std::wstring& n) { return _wcsicmp(n.c_str(), name.c_str()) == 0; });
}

// A profile someone pasted. It comes from anywhere, so only known settings with sensible values are taken from it, and
// the exe names, which become a file name here, must be plain ones.
struct PastedProfile {
    std::wstring name;
    std::vector<std::wstring> exes;
    IniLines settings;
    bool Ok() const { return !exes.empty() && !settings.empty(); }
};
inline PastedProfile ReadPasted(const std::wstring& text) {
    PastedProfile out;
    if (text.size() > 64 * 1024) return out;
    for (const auto& [key, value] : ParseProfile(text)) {
        if (key == L"game.name") out.name = value.substr(0, 60);
        if (key == L"game.exe") {
            for (const std::wstring& exe : SplitNames(value)) {
                const bool plain = exe.size() > 4 && exe.size() < 120 && _wcsicmp(exe.c_str() + exe.size() - 4, L".exe") == 0 &&
                                   exe.find_first_of(L"<>:\"/\\|?*") == std::wstring::npos && exe[0] != L'.' &&
                                   std::none_of(exe.begin(), exe.end(), [](wchar_t c) { return c < 32; });
                if (plain) out.exes.push_back(exe);
            }
        }
        if (key == L"settings.presetname") {
            for (const wchar_t* known : {L"Off", L"Mild", L"Wide", L"Narrow", L"Strong", L"Custom"})
                if (_wcsicmp(value.c_str(), known) == 0) out.settings.push_back({L"presetName", known});
            continue;
        }
        if (value.empty() || value.size() > 5 || value.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
        for (const LookNumber& n : kLookNumbers)
            if (_wcsicmp(key.c_str(), (std::wstring(L"settings.") + n.key).c_str()) == 0 && _wtoi(value.c_str()) <= 10000) out.settings.push_back({n.key, value});
        for (const LookSwitch& s : kLookSwitches)
            if (_wcsicmp(key.c_str(), (std::wstring(L"settings.") + s.key).c_str()) == 0) out.settings.push_back({s.key, _wtoi(value.c_str()) ? L"1" : L"0"});
    }
    if (out.name.empty() && !out.exes.empty()) out.name = out.exes[0].substr(0, out.exes[0].size() - 4);
    return out;
}

inline std::wstring IniText(const std::wstring& path, const wchar_t* section, const wchar_t* key) {
    wchar_t text[512] = {};
    GetPrivateProfileStringW(section, key, L"", text, 512, path.c_str());
    return text;
}

// The profile in `dir` for this exe, or empty. Exe names are compared without regard to case.
inline std::wstring FindProfileFile(const std::wstring& dir, const std::wstring& exe) {
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((dir + L"\\*.ini").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return {};
    std::wstring match;
    do {
        const std::wstring path = dir + L"\\" + found.cFileName;
        std::wstring names;
        for (const auto& [key, value] : ReadProfile(path))
            if (key == L"game.exe") names = value;
        if (HasName(SplitNames(names), exe)) match = path;
    } while (match.empty() && FindNextFileW(search, &found));
    FindClose(search);
    return match;
}

// "IntoTheRadius2-Win64-Shipping.exe" -> "IntoTheRadius2"
inline std::wstring NameFromExe(std::wstring exe) {
    for (const wchar_t* tail : {L".exe", L"-win64-shipping", L"-wingdk-shipping"}) {
        const size_t n = wcslen(tail);
        if (exe.size() > n && _wcsicmp(exe.c_str() + exe.size() - n, tail) == 0) exe.resize(exe.size() - n);
    }
    return exe;
}

class GameProfile {
public:
    GameProfile() = default;
    GameProfile(const std::wstring& readyMadeDir, const std::wstring& ownDir, const std::wstring& exe) : exe_(exe), ownDir_(ownDir) {
        const std::wstring readyMade = FindProfileFile(readyMadeDir, exe);
        ownPath_ = FindProfileFile(ownDir, exe);
        readyMade_ = !readyMade.empty();
        exists_ = readyMade_ || !ownPath_.empty();
        for (const std::wstring& path : {readyMade, ownPath_}) {
            if (path.empty()) continue;
            for (const auto& [key, value] : ReadProfile(path)) {
                if (key == L"game.name" && !value.empty()) name_ = value;
                if (key == L"game.use") inUse_ = value != L"0";
                if (!key.starts_with(L"settings.")) continue;
                lines_.push_back({key.substr(9), value});
                if (path == ownPath_) ownSettings_ = true;
                else readyMadeLines_.push_back(lines_.back());
            }
        }
        if (name_.empty()) name_ = NameFromExe(exe);
    }

    const std::wstring& Exe() const { return exe_; }
    const std::wstring& Name() const { return name_; }
    bool Exists() const { return exists_; }
    bool InUse() const { return exists_ && inUse_; }
    void Apply(GameLook* look) const { ApplyLines(lines_, look); }
    // The program came with settings for this game, and the same without what the player changed in them.
    bool ReadyMade() const { return readyMade_; }
    void ApplyReadyMade(GameLook* look) const { ApplyLines(readyMadeLines_, look); }
    // The player has settings of their own for it, so there is something to put back.
    bool HasOwnSettings() const { return ownSettings_; }
    // Forgets those. What's left is the ready-made profile, if any; load it anew.
    bool DeleteOwn() const { return ownPath_.empty() || DeleteFileW(ownPath_.c_str()); }

    void SetInUse(bool on) {
        Write(L"game", L"use", on ? L"1" : L"0");
        inUse_ = on;
    }
    // Saves these settings to the player's own copy of the profile, starting it if there is none.
    void Save(const IniLines& lines) {
        for (const auto& [key, value] : lines) {
            Write(L"settings", key.c_str(), value);
            lines_.push_back({key, value});  // later lines win
            ownSettings_ = true;
        }
    }

    // The player has their own file for this game already.
    bool HasOwn() const { return !ownPath_.empty(); }

    // The profile as text to give to someone. It lists every setting, so that they see the same as the player: one left
    // out would stay as they have it. Custom's numbers are only there with Custom, as nothing else uses them.
    std::wstring Text(const GameLook& look) const {
        std::wstring text = L"[game]\r\nname=" + name_ + L"\r\nexe=" + exe_ + L"\r\n[settings]\r\n";
        const IniLines lines = LookLines(look);
        for (size_t i = 0; i < lines.size(); ++i) {
            const bool slider = i >= 1 && i <= std::size(kLookNumbers);
            if (!slider || look.presetName == L"Custom") text += lines[i].first + L"=" + lines[i].second + L"\r\n";
        }
        return text;
    }

    // Puts a pasted profile in place of the player's own one, if any.
    void Replace(const PastedProfile& pasted) {
        if (!ownPath_.empty()) DeleteFileW(ownPath_.c_str());
        ownPath_.clear();
        name_ = pasted.name;
        Save(pasted.settings);
        std::wstring exes;
        for (const std::wstring& e : pasted.exes) exes += (exes.empty() ? L"" : L",") + e;
        Write(L"game", L"exe", exes);
        inUse_ = true;
    }

private:
    void Write(const wchar_t* section, const wchar_t* key, const std::wstring& value) {
        if (ownPath_.empty()) {
            CreateDirectoryW(ownDir_.c_str(), nullptr);
            std::wstring stem = exe_;
            if (stem.size() > 4 && _wcsicmp(stem.c_str() + stem.size() - 4, L".exe") == 0) stem.resize(stem.size() - 4);
            ownPath_ = ownDir_ + L"\\" + stem + L".ini";
            MakeUnicodeIni(ownPath_);
            WritePrivateProfileStringW(L"game", L"name", name_.c_str(), ownPath_.c_str());
            WritePrivateProfileStringW(L"game", L"exe", exe_.c_str(), ownPath_.c_str());
            exists_ = true;
        }
        WritePrivateProfileStringW(section, key, value.c_str(), ownPath_.c_str());
    }

    std::wstring exe_, name_, ownDir_, ownPath_;
    bool exists_ = false, inUse_ = true, readyMade_ = false, ownSettings_ = false;
    IniLines lines_, readyMadeLines_;
};

}  // namespace pox
