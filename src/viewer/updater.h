// Finds a newer release on GitHub, downloads it and has it installed. The work is done on a thread of its own, so the
// picture keeps moving; the viewer asks for the state now and then.
//
// The download must match the SHA-256 GitHub lists for it. Update.ps1, which was installed along with the viewer, checks that
// again in a folder only administrators can write to, and then runs the new version's own Install.ps1. Windows asks the
// player for permission. The files can be replaced while the viewer runs; it then starts the new one and closes.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../common/shared.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace pox {

inline constexpr wchar_t kReleaseRepo[] = L"Pox4ever/PukeFreeSpectator";
inline constexpr size_t kMostJson = 4 << 20, kMostPackage = 200 << 20;

// "2026.12.23" or "v2026.12.23.1" as numbers. Empty if it's anything else, so a version is always safe in a file name.
inline std::vector<int> VersionParts(std::wstring text) {
    if (!text.empty() && (text[0] == L'v' || text[0] == L'V')) text.erase(0, 1);
    std::vector<int> parts;
    int value = 0, digits = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        const wchar_t c = i < text.size() ? text[i] : L'.';
        if (c >= L'0' && c <= L'9' && ++digits <= 8) {
            value = value * 10 + (c - L'0');
        } else if (c == L'.' && digits > 0) {
            parts.push_back(value);
            value = digits = 0;
        } else {
            return {};
        }
    }
    return parts.size() <= 6 ? parts : std::vector<int>{};
}

// Whether `a` is a later version than `b`. A missing part counts as 0. False if either isn't a version.
inline bool Newer(const std::wstring& a, const std::wstring& b) {
    std::vector<int> x = VersionParts(a), y = VersionParts(b);
    if (x.empty() || y.empty()) return false;
    x.resize(6);
    y.resize(6);
    return x > y;
}

struct Release {
    std::wstring version;  // without the v
    std::wstring url;      // its package
    std::wstring sha256;   // 64 lower-case hex digits
};

// Reads GitHub's answer about the latest release. Nothing if it has no package that can be checked: one named
// PukeFreeSpectator-<version>.zip, under `downloads`, with its SHA-256.
inline std::optional<Release> ReleaseFromJson(const std::string& json, const std::wstring& downloads) {
    using namespace winrt::Windows::Data::Json;
    // C++/WinRT remembers Windows' JSON reader, but COM unloads it when the last thread using COM ends, and each check has a
    // thread of its own: the second one then crashed. This keeps COM up until the program ends.
    static const HRESULT keepCom = [] {
        CO_MTA_USAGE_COOKIE cookie{};
        return CoIncrementMTAUsage(&cookie);
    }();
    if (FAILED(keepCom)) return {};
    const auto text = [](const JsonObject& o, const wchar_t* key) -> std::wstring {
        const IJsonValue v = o.TryLookup(key);
        return v && v.ValueType() == JsonValueType::String ? std::wstring(v.GetString()) : std::wstring();
    };
    try {
        JsonObject root{nullptr};
        if (!JsonObject::TryParse(winrt::to_hstring(json), root)) return {};
        Release r;
        r.version = text(root, L"tag_name");
        if (VersionParts(r.version).empty()) return {};
        if (r.version[0] == L'v' || r.version[0] == L'V') r.version.erase(0, 1);
        const IJsonValue assets = root.TryLookup(L"assets");
        if (!assets || assets.ValueType() != JsonValueType::Array) return {};
        for (const IJsonValue& a : assets.GetArray()) {
            if (a.ValueType() != JsonValueType::Object) continue;
            const JsonObject asset = a.GetObject();
            if (text(asset, L"name") != L"PukeFreeSpectator-" + r.version + L".zip") continue;
            r.url = text(asset, L"browser_download_url");
            const std::wstring digest = text(asset, L"digest");
            if (r.url.rfind(downloads, 0) != 0 || digest.rfind(L"sha256:", 0) != 0) return {};
            r.sha256 = digest.substr(7);
            for (wchar_t& c : r.sha256) {
                if (c >= L'A' && c <= L'F') c += L'a' - L'A';
                if (!(c >= L'0' && c <= L'9') && !(c >= L'a' && c <= L'f')) return {};
            }
            if (r.sha256.size() != 64) return {};
            return r;
        }
    } catch (const winrt::hresult_error&) {
    }
    return {};
}

inline std::wstring Sha256(const std::vector<uint8_t>& data) {
    uint8_t hash[32] = {};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
    const NTSTATUS status = BCryptHash(algorithm, nullptr, 0, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), hash, sizeof(hash));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) return {};
    std::wstring out;
    for (const uint8_t b : hash) {
        wchar_t two[3];
        swprintf_s(two, L"%02x", b);
        out += two;
    }
    return out;
}

// Fetches a page. Returns the HTTP status, or 0 if there was no complete answer. Only https, except from a test's own server.
inline DWORD HttpGet(const std::wstring& url, size_t most, std::vector<uint8_t>* out) {
    struct Handle {
        HINTERNET h = nullptr;
        ~Handle() { if (h) WinHttpCloseHandle(h); }
    };
    out->clear();
    URL_COMPONENTS u{sizeof(u)};
    wchar_t host[256] = {};
    u.lpszHostName = host;
    u.dwHostNameLength = 256;
    u.dwUrlPathLength = u.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || (u.nScheme != INTERNET_SCHEME_HTTPS && !UnderTest())) return 0;
    Handle session, connection, request;
    session.h = WinHttpOpen(L"PukeFreeSpectator", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) return 0;
    WinHttpSetTimeouts(session.h, 5000, 5000, 5000, 15000);
    connection.h = WinHttpConnect(session.h, host, u.nPort, 0);
    if (!connection.h) return 0;
    // Redirects are followed (GitHub's downloads need it), but never from https to http.
    request.h = WinHttpOpenRequest(connection.h, L"GET", u.lpszUrlPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   WINHTTP_FLAG_REFRESH | (u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
    if (!request.h || !WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.h, nullptr))
        return 0;
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) return status;
    for (;;) {
        uint8_t part[65536];
        DWORD got = 0;
        if (!WinHttpReadData(request.h, part, sizeof(part), &got) || out->size() + got > most) return 0;
        if (!got) return status;
        out->insert(out->end(), part, part + got);
    }
}

class Updater {
public:
    enum class State { NotInstalled, Idle, Checking, UpToDate, Available, Downloading, Ready, Installing, Installed, Declined, Failed };
    struct Status {
        State state = State::NotInstalled;
        std::wstring latest;  // the newest version, once known
        std::wstring error;   // what went wrong, if it failed
        bool operator==(const Status&) const = default;
    };

    // `dir` is where the viewer is, `downloads` where to keep the package. A copy without version.txt and Update.ps1 beside
    // it was built here rather than installed, and is left alone.
    void Init(const std::wstring& dir, const std::wstring& downloads) {
        dir_ = dir;
        downloads_ = downloads;
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir + L"\\version.txt").c_str(), L"r") == 0 && f) {
            wchar_t line[64] = {};
            if (fgetws(line, 64, f)) version_ = line;
            fclose(f);
        }
        while (!version_.empty() && iswspace(version_.back())) version_.pop_back();
        if (VersionParts(version_).empty() || GetFileAttributesW((dir + L"\\Update.ps1").c_str()) == INVALID_FILE_ATTRIBUTES) return;
        api_ = std::wstring(L"https://api.github.com/repos/") + kReleaseRepo + L"/releases/latest";
        packages_ = std::wstring(L"https://github.com/") + kReleaseRepo + L"/releases/download/";
        if (UnderTest()) {  // a test never asks GitHub, only its own server, if it has one
            wchar_t server[200] = {};
            if (!GetEnvironmentVariableW(L"POX_UPDATE_TEST_SERVER", server, 200)) return;
            packages_ = server;
            api_ = packages_ + L"latest";
        }
        shared_->status.state = State::Idle;
    }

    const std::wstring& Version() const { return version_; }
    Status Get() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->status;
    }

    // Looks for a newer release, and downloads it too if asked.
    void Check(bool download) {
        if (!Begin(State::Checking)) return;
        std::thread([=, shared = shared_, api = api_, packages = packages_, mine = version_, folder = downloads_] {
            std::vector<uint8_t> data;
            const DWORD status = HttpGet(api, kMostJson, &data);
            if (status == 404) return shared->Set(State::Failed, L"No update found on GitHub");
            if (status != 200) return shared->Set(State::Failed, L"Couldn't reach GitHub");
            const auto release = ReleaseFromJson(std::string(data.begin(), data.end()), packages);
            if (!release) return shared->Set(State::Failed, L"No update found on GitHub");
            {
                std::lock_guard lock(shared->mutex);
                shared->release = *release;
                shared->status.latest = release->version;
            }
            if (!Newer(release->version, mine)) return shared->Set(State::UpToDate);
            if (download) Fetch(*shared, folder);
            else shared->Set(State::Available);
        }).detach();
    }

    void Download() {
        if (!Begin(State::Downloading)) return;
        std::thread([shared = shared_, folder = downloads_] { Fetch(*shared, folder); }).detach();
    }

    // Installs what was downloaded. Windows asks for permission first. The state then says how it went.
    void Install() {
        if (Get().state == State::Ready && Begin(State::Installing)) std::thread(InstallJob(true)).detach();
    }
    // The same for a viewer that's closing: to be called once everything else is gone, since it waits for the player's answer.
    std::function<void()> InstallAfterClosing() { return InstallJob(false); }

private:
    std::function<void()> InstallJob(bool wait) const {
        return [shared = shared_, dir = dir_, folder = downloads_, wait] {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            Release release;
            {
                std::lock_guard lock(shared->mutex);
                release = shared->release;
            }
            wchar_t system[MAX_PATH] = {};
            GetSystemDirectoryW(system, MAX_PATH);
            const std::wstring powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
            std::wstring arguments = L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + dir + L"\\Update.ps1\" -Zip \"" +
                                     PackagePath(folder, release) + L"\" -Sha256 " + release.sha256;
            if (UnderTest()) arguments += L" -TestTarget \"" + dir + L"\"";
            SHELLEXECUTEINFOW e{sizeof(e)};
            e.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            e.lpVerb = UnderTest() ? L"open" : L"runas";
            e.lpFile = powershell.c_str();
            e.lpParameters = arguments.c_str();
            e.nShow = SW_HIDE;
            if (!ShellExecuteExW(&e)) return shared->Set(GetLastError() == ERROR_CANCELLED ? State::Declined : State::Failed, L"The update couldn't be started");
            if (!e.hProcess) return shared->Set(State::Failed, L"The update couldn't be started");
            DWORD code = 1;
            if (wait && WaitForSingleObject(e.hProcess, 180000) == WAIT_OBJECT_0) GetExitCodeProcess(e.hProcess, &code);
            CloseHandle(e.hProcess);
            shared->Set(code == 0 ? State::Installed : State::Failed, L"The update couldn't be installed");
        };
    }

    // Kept alive by whichever of the viewer and the thread goes last: closing the viewer doesn't wait for a slow network.
    struct Shared {
        std::mutex mutex;
        Status status;
        Release release;
        void Set(State state, const wchar_t* error = L"") {
            std::lock_guard lock(mutex);
            status.state = state;
            status.error = state == State::Failed ? error : L"";
        }
    };

    static std::wstring PackagePath(const std::wstring& folder, const Release& r) { return folder + L"\\PukeFreeSpectator-" + r.version + L".zip"; }

    static bool ReadFileInto(const std::wstring& path, std::vector<uint8_t>* out) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
        out->clear();
        uint8_t part[65536];
        for (size_t got; (got = fread(part, 1, sizeof(part), f)) > 0 && out->size() + got <= kMostPackage;) out->insert(out->end(), part, part + got);
        fclose(f);
        return true;
    }

    static void Fetch(Shared& shared, const std::wstring& folder) {
        Release release;
        {
            std::lock_guard lock(shared.mutex);
            release = shared.release;
        }
        shared.Set(State::Downloading);
        const std::wstring path = PackagePath(folder, release), part = path + L".part";
        std::vector<uint8_t> data;
        if (ReadFileInto(path, &data) && Sha256(data) == release.sha256) return shared.Set(State::Ready);  // from an earlier time
        if (HttpGet(release.url, kMostPackage, &data) != 200) return shared.Set(State::Failed, L"The download didn't finish");
        if (Sha256(data) != release.sha256) return shared.Set(State::Failed, L"The download was damaged");
        CreateDirectoryW(folder.c_str(), nullptr);
        // Packages of earlier updates.
        WIN32_FIND_DATAW found{};
        const HANDLE search = FindFirstFileW((folder + L"\\PukeFreeSpectator-*.zip*").c_str(), &found);
        if (search != INVALID_HANDLE_VALUE) {
            do DeleteFileW((folder + L"\\" + found.cFileName).c_str());
            while (FindNextFileW(search, &found));
            FindClose(search);
        }
        FILE* f = nullptr;
        bool written = _wfopen_s(&f, part.c_str(), L"wb") == 0 && f;
        if (f) {
            written = fwrite(data.data(), 1, data.size(), f) == data.size();
            written = fclose(f) == 0 && written;
        }
        if (!written || !MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return shared.Set(State::Failed, L"The download couldn't be saved");
        shared.Set(State::Ready);
    }

    // One thing at a time.
    bool Begin(State next) {
        std::lock_guard lock(shared_->mutex);
        const State now = shared_->status.state;
        if (now == State::NotInstalled || now == State::Checking || now == State::Downloading || now == State::Installing || now == State::Installed) return false;
        shared_->status.state = next;
        shared_->status.error.clear();
        return true;
    }

    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    std::wstring dir_, downloads_, version_, api_, packages_;
};

}  // namespace pox
