// Stabilized desktop view of a VR game, with a floating control panel that's hidden from capture.
// Keys: 0 off, 1 Wide, 2 Narrow, 3 Mild, 4 Strong, 5 Custom, T control panel, V overlays, M mirror fallback,
// C compositor capture, U keep upright, E swap main eye, D both eyes, S symmetric FOV, G gamma fix, B blur-fill edges,
// X swap general and game settings, P mirror pose mode, F fullscreen, Esc quit.
//
// Capture sources. Overlay-free frames come from the OpenXR layer (OpenXR games) or from pox_compositor.dll, which
// the viewer loads into SteamVR's compositor (any SteamVR game). SteamVR's mirror is optional and off by default: it
// doesn't stabilize properly and includes overlays and the SteamVR interface.
//
// A game can have its own settings (game_profiles.h); they're used while that game runs.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../common/data_dir.h"
#include "../common/process_name.h"
#include "../common/shared.h"
#include "../common/stabilizer.h"
#include "../compositor/load_into_compositor.h"
#include "capture_reader.h"
#include "clipboard.h"
#include "frame_limiter.h"
#include "game_profiles.h"
#include "hint.h"
#include "idle_picture.h"
#include "panel.h"
#include "rtss_guard.h"
#include "steamvr_source.h"
#include "updater.h"
#include "warp_renderer.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint64_t kLayerFreshMs = 1000;
constexpr wchar_t kOffName[] = L"Off";
constexpr wchar_t kCustomName[] = L"Custom";
constexpr size_t kMaxPresetName = 40;
const pox::Params kCustomDefaults = pox::PresetParams(pox::Preset::Strong);

struct OutputSize {
    const wchar_t* name;
    UINT width, height;
};
// A fixed size gives OBS a constant picture, whatever size the window is.
constexpr OutputSize kOutputSizes[] = {{L"Window", 0, 0}, {L"720p", 1280, 720}, {L"1080p", 1920, 1080}, {L"1440p", 2560, 1440}};
constexpr int kOutputSizeCount = static_cast<int>(sizeof(kOutputSizes) / sizeof(kOutputSizes[0]));

// The most pictures drawn a second. The first is for no limit.
struct FrameRate {
    const wchar_t* name;
    int perSecond;
};
constexpr FrameRate kFrameRates[] = {{L"No limit", 0}, {L"30", 30}, {L"60", 60}, {L"120", 120}};
constexpr int kFrameRateCount = static_cast<int>(sizeof(kFrameRates) / sizeof(kFrameRates[0]));
int FrameRateIndex(int perSecond) {
    for (int i = 0; i < kFrameRateCount; ++i)
        if (kFrameRates[i].perSecond == perSecond) return i;
    return -1;
}

struct NamedPreset {
    std::wstring name;
    pox::Params params;
    bool builtIn;
};

// Tests point this at their own folder, so they can't touch real settings.
std::wstring TestSettingsDir() {
    wchar_t dir[MAX_PATH] = {};
    return GetEnvironmentVariableW(L"POX_VIEWER_TEST_DIR", dir, MAX_PATH) > 0 ? std::wstring(dir) : std::wstring();
}

std::wstring SettingsDir() {
    std::wstring out = TestSettingsDir();
    if (!out.empty()) return out;
    return pox::DataDir();
}
std::wstring SettingsPath() { return SettingsDir() + L"\\viewer.ini"; }
std::wstring PresetsPath() { return SettingsDir() + L"\\presets.ini"; }
std::wstring OwnProfilesDir() { return SettingsDir() + L"\\profiles"; }
std::wstring ExeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const std::wstring exe = path;
    return exe.substr(0, exe.find_last_of(L"\\/"));
}
// The profiles that come with the program, beside it.
std::wstring ReadyMadeProfilesDir() {
    if (const std::wstring test = TestSettingsDir(); !test.empty()) return test + L"\\readymade";
    return ExeDir() + L"\\profiles";
}

// What to do about new versions, as in the panel.
enum Updates { kUpdateAutomatic, kUpdateTell, kUpdateOff };

// What the window shows while no game is being captured, as in the panel.
enum Idle { kIdleNothing, kIdleBlack, kIdlePicture };

// The GameLook part can be different per game; the rest is the same for all.
struct Settings : pox::GameLook {
    bool showOverlays = false;
    bool mirrorFallback = false;
    bool compositorCapture = true;
    bool startWithSteamVR = true;  // SteamVR starts the viewer along with itself
    bool panelVisible = true;
    int panelWidth = 0, panelHeight = 0;  // the controls panel's, if the player sized it
    int outputSize = 0;
    int frameRate = 60;  // one of kFrameRates
    int eye = 0;  // the main (dominant) eye
    int idle = kIdleNothing;
    std::wstring idlePicture;  // the file for kIdlePicture
    int updates = kUpdateAutomatic;
    std::wstring triedUpdate;  // the last version it began to install by itself. Once is enough: the player may have said no
    pox::MirrorPoseMode poseMode = pox::MirrorPoseMode::RenderPose;
};

Settings LoadSettings() {
    Settings s;
    const std::wstring path = SettingsPath();
    auto read = [&](const wchar_t* key, int fallback) { return static_cast<int>(GetPrivateProfileIntW(L"viewer", key, fallback, path.c_str())); };
    pox::IniLines look;
    for (const auto& [key, unused] : pox::LookLines({})) look.push_back({key, pox::IniText(path, L"viewer", key.c_str())});
    pox::ApplyLines(look, &s);
    if (look[0].second.empty()) {
        // Settings from before named presets stored a number.
        constexpr const wchar_t* kOldNames[] = {L"Off", L"Wide", L"Narrow", L"Mild", L"Strong"};
        const int old = read(L"preset", 4);
        s.presetName = kOldNames[std::clamp(old, 0, 4)];
    }
    s.showOverlays = read(L"showOverlays", s.showOverlays) != 0;
    s.mirrorFallback = read(L"useMirror", s.mirrorFallback) != 0;
    s.compositorCapture = read(L"compositorCapture", s.compositorCapture) != 0;
    s.startWithSteamVR = read(L"startWithSteamVR", s.startWithSteamVR) != 0;
    s.panelVisible = read(L"panelVisible", s.panelVisible) != 0;
    s.panelWidth = std::max(0, read(L"panelWidth", 0));
    s.panelHeight = std::max(0, read(L"panelHeight", 0));
    s.outputSize = std::clamp(read(L"outputSize", s.outputSize), 0, kOutputSizeCount - 1);
    if (const int rate = read(L"frameRate", s.frameRate); FrameRateIndex(rate) >= 0) s.frameRate = rate;
    s.eye = read(L"eye", s.eye) ? 1 : 0;
    s.idle = std::clamp(read(L"idle", s.idle), 0, 2);
    s.idlePicture = pox::IniText(path, L"viewer", L"idlePicture");
    s.updates = std::clamp(read(L"updates", s.updates), 0, 2);
    s.triedUpdate = pox::IniText(path, L"viewer", L"triedUpdate");
    s.poseMode = read(L"mirrorPoseLatest", 0) ? pox::MirrorPoseMode::Latest : pox::MirrorPoseMode::RenderPose;
    return s;
}

pox::IniLines SettingsLines(const Settings& s) {
    pox::IniLines out = pox::LookLines(s);
    const auto add = [&](const wchar_t* key, int value) { out.push_back({key, std::to_wstring(value)}); };
    add(L"showOverlays", s.showOverlays);
    add(L"useMirror", s.mirrorFallback);
    add(L"compositorCapture", s.compositorCapture);
    add(L"startWithSteamVR", s.startWithSteamVR);
    add(L"panelVisible", s.panelVisible);
    add(L"panelWidth", s.panelWidth);
    add(L"panelHeight", s.panelHeight);
    add(L"outputSize", s.outputSize);
    add(L"frameRate", s.frameRate);
    add(L"eye", s.eye);
    add(L"idle", s.idle);
    out.push_back({L"idlePicture", s.idlePicture});
    add(L"updates", s.updates);
    out.push_back({L"triedUpdate", s.triedUpdate});
    add(L"mirrorPoseLatest", s.poseMode == pox::MirrorPoseMode::Latest);
    return out;
}

// Writes what changed since the last time, which `saved` holds.
void SaveSettings(const Settings& s, pox::IniLines* saved) {
    pox::IniLines lines = SettingsLines(s);
    if (lines == *saved) return;
    const std::wstring path = SettingsPath();
    if (std::any_of(s.idlePicture.begin(), s.idlePicture.end(), [](wchar_t c) { return c > 126; })) pox::ConvertToUnicodeIni(path);
    for (size_t i = 0; i < lines.size(); ++i)
        if (saved->empty() || (*saved)[i] != lines[i]) WritePrivateProfileStringW(L"viewer", lines[i].first.c_str(), lines[i].second.c_str(), path.c_str());
    if (saved->empty()) {  // settings from earlier versions
        for (const wchar_t* old : {L"preset", L"mirrorFallback", L"poseMode"}) WritePrivateProfileStringW(L"viewer", old, nullptr, path.c_str());
    }
    *saved = std::move(lines);
}

// Saved presets live in their own file, one section per preset.
std::vector<NamedPreset> LoadUserPresets() {
    std::vector<NamedPreset> out;
    const std::wstring path = PresetsPath();
    std::vector<wchar_t> names(65536);
    const DWORD length = GetPrivateProfileSectionNamesW(names.data(), static_cast<DWORD>(names.size()), path.c_str());
    for (const wchar_t* p = names.data(); p < names.data() + length && *p; p += wcslen(p) + 1) {
        auto read = [&](const wchar_t* key) { return static_cast<float>(GetPrivateProfileIntW(p, key, 0, path.c_str())) / 100.0f; };
        out.push_back({p, {read(L"outside"), read(L"inside"), read(L"deadZone"), read(L"crop")}, false});
    }
    std::sort(out.begin(), out.end(), [](const NamedPreset& a, const NamedPreset& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    return out;
}

void WriteUserPreset(const std::wstring& name, const pox::Params& params) {
    const std::wstring path = PresetsPath();
    pox::MakeUnicodeIni(path);
    auto write = [&](const wchar_t* key, float value) { WritePrivateProfileStringW(name.c_str(), key, std::to_wstring(pox::Hundredths(value)).c_str(), path.c_str()); };
    write(L"outside", params.smoothOutside);
    write(L"inside", params.smoothInsidePct);
    write(L"deadZone", params.deadZoneDeg);
    write(L"crop", params.cropDeg);
}

enum class Source { None, Layer, Mirror };

// The Custom preset's sliders. Each goes from 0 to `most`, in steps of `step`.
struct SliderDef {
    const wchar_t* name;
    const wchar_t* format;
    float pox::Params::*field;
    float most, step;
};
constexpr int kSliderCount = 4;
const SliderDef kSliders[kSliderCount] = {
    {L"Dead zone (bigger is steadier)", L"%.1f\u00B0", &pox::Params::deadZoneDeg, 30.0f, 0.1f},
    {L"Follow inside it (lower is steadier)", L"%.2f%%", &pox::Params::smoothInsidePct, 5.0f, 0.01f},
    {L"Follow outside it (lower is steadier)", L"%.1f", &pox::Params::smoothOutside, 100.0f, 0.1f},
    {L"Crop (bigger hides the edges)", L"%.1f\u00B0", &pox::Params::cropDeg, 35.0f, 0.1f},
};

// With its capture method on "Automatic", OBS's Window Capture goes by the window's class name. Only for names it knows
// does it use Windows.Graphics.Capture; for others it uses BitBlt, which gets black from a window drawn by the graphics
// card. Any name with "Mozilla" in it counts (choose_method in OBS's window-capture.c), hence the ending. OBS also finds
// the window again by this name: change it, and everyone has to pick the window anew in OBS.
constexpr wchar_t kViewerClass[] = L"PoxVrViewer.Mozilla";

class Viewer {
public:
    Settings settings = LoadSettings();

    bool Create(HINSTANCE instance, const wchar_t* commandLine) {
        launchedBySteamVR_ = wcsstr(commandLine, L"--from-steamvr") != nullptr;
        // One viewer at a time: SteamVR may start one while the player already has one open. Two would fight over the
        // shared memory.
        wchar_t suffix[32] = {};
        GetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", suffix, 32);
        oneViewer_ = CreateMutexW(nullptr, FALSE, (std::wstring(L"Local\\PoxVrTools.Viewer") + suffix).c_str());
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND other = FindWindowW(kViewerClass, nullptr);
            if (!other) other = FindWindowW(L"PoxVrViewer", nullptr);  // an older version
            if (other) {
                if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
                SetForegroundWindow(other);
            }
            return false;
        }
        rtssGuard_.Init();  // before the main window exists, so OBS can't attach first
        ReloadPresets();
        if (!KnownPreset(settings.presetName)) settings.presetName = L"Strong";  // e.g. a deleted preset
        WNDCLASSW wc{};
        wc.lpfnWndProc = &Viewer::WndProc;
        wc.hInstance = instance;
        wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));  // viewer.rc
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kViewerClass;
        RegisterClassW(&wc);
        WNDCLASSW pc{};
        pc.lpfnWndProc = &Viewer::PictureProc;
        pc.hInstance = instance;
        pc.lpszClassName = L"PoxVrPicture";
        RegisterClassW(&pc);
        RECT r{0, 0, 1280, 720};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        // Without a surface of its own the window is see-through wherever nothing is drawn. The picture is in a child
        // window, hidden while waiting for a game, so that OBS's Window Capture shows what's below it instead of black.
        // Releasing the swap chain wouldn't do: Windows keeps showing its last frame.
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"PukeFreeSpectator", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, this);
        if (!hwnd_) return false;
        picture_ = CreateWindowExW(0, pc.lpszClassName, L"", WS_CHILD, 0, 0, 1280, 720, hwnd_, nullptr, instance, nullptr);
        if (!picture_) return false;
        LockOrFreeSize();  // as it was left last time
        SizeWindowToOutput();
        ShowWindow(hwnd_, SW_SHOW);
        wchar_t logPath[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"POX_VIEWER_LOG", logPath, MAX_PATH) > 0 && _wfopen_s(&log_, logPath, L"w") == 0 && log_)
            fputs("tick,dt,preset,source,frame,angleDeg,sx,sy,sz,sw,vx,vy,vz,vw\n", log_);
        if (!mapping_.Open()) {
            MessageBoxW(hwnd_, L"Could not open shared memory. A different version of the layer may be running.", L"PukeFreeSpectator", MB_ICONERROR);
            return false;
        }
        updater_.Init(ExeDir(), SettingsDir() + L"\\update");
        if (settings.updates != kUpdateOff) updater_.Check(settings.updates == kUpdateAutomatic);
        CreatePanel(instance);
        hint_.Create(instance, hwnd_, [this] {
            TogglePanel();
            SetForegroundWindow(panel_.hwnd());
        });
        UpdateTitle();
        if (wcsstr(commandLine, L"--after-update")) SetStatus(L"Updated to " + updater_.Version());
        return true;
    }

    int Run() {
        MSG msg{};
        while (running_) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) running_ = false;
                // Shortcut keys keep working while a panel control has focus, except when typing a name.
                if (msg.message == WM_KEYDOWN && panel_.Owns(msg.hwnd)) {
                    if (panel_.IsNameBox(msg.hwnd) ? panel_.OnNameKey(msg.wParam) : IsShortcut(msg.wParam) && (OnKey(msg.wParam), true)) continue;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            pox::SharedHeader* h = mapping_.header();
            // With overlays showing the layer isn't used, so let it copy nothing.
            InterlockedExchange64(&h->viewerTickMs, settings.showOverlays ? 0 : static_cast<LONG64>(GetTickCount64()));
            InterlockedExchange(&h->requestedEye, settings.eye);
            InterlockedExchange(&h->requestBothEyes, settings.bothEyes ? 1 : 0);
            rtssGuard_.Tick();
            UpdateHint();
            LoadCompositorCapture();
            TrackGame();
            limiter_.Wait(settings.frameRate);
            if (source_ != Source::Mirror) WaitForSingleObject(mapping_.event(), 16);
            else Sleep(1);  // mirror frames have no event to wait on
            RenderLatest();
        }
        // SteamVR opened this viewer and has closed now, so nobody is playing any more.
        const bool install = closedWithSteamVR_ && MayInstallByItself();
        if (install) settings.triedUpdate = updater_.Get().latest;
        if (install) afterClosing_ = updater_.InstallAfterClosing();
        SaveChanges();
        steamvr_.Shutdown();
        CloseHandle(oneViewer_);  // what's left to do mustn't keep a new viewer from opening
        return 0;
    }
    std::function<void()> AfterClosing() const { return afterClosing_; }

private:
    static bool IsShortcut(WPARAM key) {
        return (key >= '0' && key <= '5') || key == 'T' || key == 'V' || key == 'M' || key == 'C' || key == 'U' || key == 'E' || key == 'D' || key == 'S' || key == 'G' || key == 'B' || key == 'X' || key == 'P' || key == 'F' ||
               key == VK_ESCAPE;
    }

    void ReloadPresets() {
        presets_.clear();
        const std::pair<pox::Preset, const wchar_t*> builtIns[] = {{pox::Preset::Off, kOffName}, {pox::Preset::Mild, L"Mild"}, {pox::Preset::Wide, L"Wide"}, {pox::Preset::Narrow, L"Narrow"}, {pox::Preset::Strong, L"Strong"}};
        for (const auto& [preset, name] : builtIns) presets_.push_back({name, pox::PresetParams(preset), true});
        for (NamedPreset& p : LoadUserPresets()) presets_.push_back(std::move(p));
    }

    const NamedPreset* FindPreset(const std::wstring& name) const {
        for (const NamedPreset& p : presets_) {
            if (_wcsicmp(p.name.c_str(), name.c_str()) == 0) return &p;
        }
        return nullptr;
    }

    pox::Params ActiveParams() const {
        if (settings.presetName == kCustomName) return settings.custom;
        const NamedPreset* p = FindPreset(settings.presetName);
        return p ? p->params : kCustomDefaults;
    }

    // ---- Per-game settings ----

    // The process of the game being shown, or 0. Only the OpenXR layer runs inside the game; for the other sources SteamVR
    // says which game it is.
    DWORD GameProcess() {
        if (source_ == Source::None) return 0;
        if (source_ == Source::Layer && producer_ == pox::Producer::Game) return producerPid_;
        return steamvr_.TryConnect() ? steamvr_.SceneProcess() : 0;
    }

    // Stays connected to SteamVR while it runs: that's how the game is known for most sources, and how the viewer is
    // registered to start along with SteamVR. A viewer SteamVR started closes with it.
    void KeepSteamVR() {
        const uint64_t now = GetTickCount64();
        if (now - lastSteamVRCheckMs_ < 2000) return;
        lastSteamVRCheckMs_ = now;
        const bool running = pox::FindProcess(L"vrserver.exe") != 0;
        if (steamvr_.Connected()) steamvr_.KeepUp();
        else if (running) steamvr_.TryConnect();
        // Only the capture driver needs it. An OpenXR game's own layer sees the game's image either way.
        const bool fromGame = source_ == Source::Layer && producer_ == pox::Producer::Game;
        steamvr_.KeepLayersApart(!settings.showOverlays && !fromGame && pox::CaptureDriverActive());
        sawSteamVR_ = sawSteamVR_ || steamvr_.Connected();
        if (launchedBySteamVR_ && (steamvr_.TakeQuit() || (sawSteamVR_ && !running))) {
            closedWithSteamVR_ = true;
            DestroyWindow(hwnd_);
            return;
        }
        if (steamvr_.Connected() && registeredOn_ != steamvr_.Connections()) {
            registeredOn_ = steamvr_.Connections();
            RegisterWithSteamVR();
        }
    }

    // Only the installed copy, which has Uninstall.ps1 beside it: a build being tried out mustn't take its place.
    static bool Installed() { return GetFileAttributesW((ExeDir() + L"\\Uninstall.ps1").c_str()) != INVALID_FILE_ATTRIBUTES; }
    void RegisterWithSteamVR() {
        if (!TestSettingsDir().empty() || !Installed()) return;
        const std::wstring manifest = ExeDir() + L"\\pukefreespectator.vrmanifest";
        if (GetFileAttributesW(manifest.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        const std::string error = steamvr_.Register(manifest, "pukefreespectator.viewer", settings.startWithSteamVR);
        if (!error.empty()) SetStatus(L"SteamVR didn't take it: " + std::wstring(error.begin(), error.end()));
    }

    // Notices which game is running, and saves what was changed while its own settings are in use. A game's settings stay
    // until it closes or another one shows up, not just until its picture stops: loading screens can do that.
    void TrackGame() {
        const uint64_t now = GetTickCount64();
        if (now - lastGameCheckMs_ < 500) return;
        lastGameCheckMs_ = now;
        SaveChanges();
        TendUpdates();
        KeepSteamVR();
        const DWORD pid = GameProcess();
        if (pid && pid != gamePid_) {
            const std::wstring exe = pox::ProcessExeNameAsWritten(pid);
            if (!exe.empty()) EnterGame(pid, exe);
        } else if (gamePid_ && pid != gamePid_ && pox::ProcessExeNameAsWritten(gamePid_) != game_.Exe()) {
            LeaveGame();
            UpdateTitle();
        }
    }

    // ---- Updates ----

    bool MayInstallByItself() const {
        const pox::Updater::Status u = updater_.Get();
        return settings.updates == kUpdateAutomatic && u.state == pox::Updater::State::Ready && u.latest != settings.triedUpdate;
    }

    void TendUpdates() {
        using State = pox::Updater::State;
        const pox::Updater::Status u = updater_.Get();
        if (u.state == State::Installed) {
            StartUpdatedViewer();
            return;
        }
        // Never while something is being shown, nor when SteamVR opened the viewer: the player has the headset on then, and
        // wouldn't see Windows asking. That one waits until SteamVR closes.
        const uint64_t now = GetTickCount64();
        if (source_ != Source::None || gamePid_ || launchedBySteamVR_ || (steamvr_.Connected() && steamvr_.SceneProcess())) busyMs_ = now;
        const bool idle = now - busyMs_ > 4000;  // a game that's already running takes a moment to show up
        if (u.state == State::Ready && (installWhenReady_ || (idle && MayInstallByItself()))) {
            installWhenReady_ = false;
            settings.triedUpdate = u.latest;
            updater_.Install();
        }
        if (!(updater_.Get() == shownUpdate_)) SyncPanel();
    }

    void UpdateButton() {
        using State = pox::Updater::State;
        const State s = updater_.Get().state;
        installWhenReady_ = s == State::Available || s == State::Ready || s == State::Declined;
        if (s == State::Available) updater_.Download();
        else if (s != State::Ready) updater_.Check(s == State::Declined);  // one that's ready is installed by TendUpdates
    }

    // The files are in place. The new viewer waits for this one to be gone.
    void StartUpdatedViewer() {
        const std::wstring exe = ExeDir() + L"\\pox_viewer.exe";
        std::wstring command = L"\"" + exe + L"\" --after-update=" + std::to_wstring(GetCurrentProcessId());
        if (launchedBySteamVR_) command += L" --from-steamvr";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, ExeDir().c_str(), &si, &pi)) {
            AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        DestroyWindow(hwnd_);
    }

    void DescribeUpdates(pox::PanelState* s) {
        using State = pox::Updater::State;
        const pox::Updater::Status u = shownUpdate_ = updater_.Get();
        const std::wstring mine = L"Version " + updater_.Version();
        s->updates = settings.updates;
        s->canUpdate = u.state != State::NotInstalled;
        s->updateButton = L"Check now";
        switch (u.state) {
            case State::NotInstalled:
                s->updateStatus = L"Built on this PC. Only an installed copy updates itself.";
                s->updateButton.clear();
                break;
            case State::Idle: s->updateStatus = mine; break;
            case State::Checking: s->updateStatus = mine + L". Checking..."; s->updateButton.clear(); break;
            case State::UpToDate: s->updateStatus = mine + L", the latest"; break;
            case State::Available:
            case State::Ready: s->updateStatus = u.latest + L" is out"; s->updateButton = L"Update"; s->updateWaiting = true; break;
            case State::Downloading: s->updateStatus = L"Downloading " + u.latest + L"..."; s->updateButton.clear(); break;
            case State::Installing:
            case State::Installed: s->updateStatus = L"Installing " + u.latest + L"..."; s->updateButton.clear(); break;
            case State::Declined: s->updateStatus = u.latest + L" wasn't allowed"; s->updateButton = L"Update"; s->updateWaiting = true; break;
            case State::Failed: s->updateStatus = u.error; s->updateButton = L"Try again"; break;
        }
    }

    void EnterGame(DWORD pid, const std::wstring& exe) {
        LeaveGame();
        gamePid_ = pid;
        game_ = pox::GameProfile(ReadyMadeProfilesDir(), OwnProfilesDir(), exe);
        if (game_.InUse()) UseGameSettings();
        UpdateTitle();
    }

    void LeaveGame() {
        UseGeneralSettings();
        gamePid_ = 0;
        game_ = {};
    }

    void UseGameSettings() {
        general_ = settings;
        game_.Apply(&settings);
        if (!KnownPreset(settings.presetName)) settings.presetName = general_.presetName;  // someone else's saved preset
        savedLook_ = settings;
        usingGameSettings_ = true;
        stabilizer_.Reset();
    }

    void UseGeneralSettings() {
        if (!usingGameSettings_) return;
        SaveGameChanges();
        static_cast<pox::GameLook&>(settings) = general_;
        if (!KnownPreset(settings.presetName)) settings.presetName = L"Strong";  // deleted meanwhile
        usingGameSettings_ = false;
        stabilizer_.Reset();
    }

    // Right away rather than on exit, so a crash or an update doesn't lose anything.
    void SaveChanges() {
        SaveGameChanges();
        Settings s = settings;
        if (usingGameSettings_) static_cast<pox::GameLook&>(s) = general_;
        SaveSettings(s, &savedSettings_);
    }

    void SaveGameChanges() {
        if (!usingGameSettings_) return;
        const pox::IniLines changed = pox::ChangedLines(savedLook_, settings);
        if (changed.empty()) return;
        game_.Save(changed);
        savedLook_ = settings;
    }

    // Swaps between the general settings and the game's own. The choice is kept for the next time. A game without its own
    // starts with a copy of the general ones.
    void SetGameSettings(bool on) {
        if (!gamePid_ || on == usingGameSettings_) return;
        if (on) {
            if (!game_.Exists()) game_.Save(pox::LookLines(settings));
            game_.SetInUse(true);
            UseGameSettings();
        } else {
            UseGeneralSettings();
            game_.SetInUse(false);
        }
    }

    // Where the game's settings come from, in a few words.
    std::wstring GameOrigin() const {
        if (!game_.ReadyMade()) return L"Yours, for this game only";
        pox::GameLook readyMade = general_;
        game_.ApplyReadyMade(&readyMade);
        const int changed = pox::CountChanges(readyMade, settings);
        if (changed == 0) return L"Ready-made";
        return L"Ready-made, " + std::to_wstring(changed) + (changed == 1 ? L" change" : L" changes");
    }

    // Puts the game back to its ready-made settings, or to the general ones if it has none.
    void ResetGameSettings() {
        if (!usingGameSettings_ || !game_.HasOwnSettings()) return;
        const bool readyMade = game_.ReadyMade();
        if (!Confirm(readyMade ? L"Put \"" + game_.Name() + L"\" back to its ready-made settings? Your changes for it will be deleted."
                               : L"Delete the settings of \"" + game_.Name() + L"\"? It goes back to the general ones."))
            return;
        UseGeneralSettings();
        const bool deleted = game_.DeleteOwn();
        game_ = pox::GameProfile(ReadyMadeProfilesDir(), OwnProfilesDir(), game_.Exe());
        if (game_.InUse()) UseGameSettings();
        UpdateTitle();
        SetStatus(!deleted ? L"Couldn't delete them" : readyMade ? L"Back to ready-made" : L"Back to general");
    }

    // This game's settings as text on the clipboard, to give to someone.
    void CopyGameSettings() {
        if (!usingGameSettings_) return;
        pox::GameLook look = settings;
        if (const NamedPreset* p = FindPreset(look.presetName); p && !p->builtIn) {  // nobody else has this preset
            look.presetName = kCustomName;
            look.custom = p->params;
        }
        SetStatus(PutText(game_.Text(look)) ? L"Copied, ready to paste" : L"Couldn't copy");
    }

    // And settings someone else copied. They say themselves which game they're for; it needn't be the one running.
    void PasteGameSettings() {
        const pox::PastedProfile pasted = pox::ReadPasted(TakeText());
        if (!pasted.Ok()) {
            SetStatus(L"No game settings copied");
            return;
        }
        const bool forThisGame = gamePid_ && pox::HasName(pasted.exes, game_.Exe());
        if (forThisGame) SaveGameChanges();
        pox::GameProfile target(ReadyMadeProfilesDir(), OwnProfilesDir(), forThisGame ? game_.Exe() : pasted.exes[0]);
        if (target.HasOwn() && !Confirm(L"Replace your own settings for \"" + target.Name() + L"\"?")) return;
        if (forThisGame) UseGeneralSettings();
        target.Replace(pasted);
        if (forThisGame) {
            game_ = pox::GameProfile(ReadyMadeProfilesDir(), OwnProfilesDir(), game_.Exe());
            UseGameSettings();
            UpdateTitle();
        }
        SetStatus(forThisGame ? L"Pasted" : L"Saved for " + pasted.name);
    }

    // The clipboard, or a file in its place during tests, which mustn't touch what the user has copied.
    bool PutText(const std::wstring& text) {
        if (TestSettingsDir().empty()) return pox::CopyText(hwnd_, text);
        FILE* f = nullptr;
        if (_wfopen_s(&f, (TestSettingsDir() + L"\\clipboard.txt").c_str(), L"w, ccs=UTF-8") != 0 || !f) return false;
        for (wchar_t c : text)
            if (c != L'\r') fputwc(c, f);
        fclose(f);
        return true;
    }
    std::wstring TakeText() {
        if (TestSettingsDir().empty()) return pox::PasteText(hwnd_);
        std::wstring text;
        FILE* f = nullptr;
        if (_wfopen_s(&f, (TestSettingsDir() + L"\\clipboard.txt").c_str(), L"r, ccs=UTF-8") != 0 || !f) return text;
        for (wint_t c; (c = fgetwc(f)) != WEOF;) text += static_cast<wchar_t>(c);
        fclose(f);
        return text;
    }

    bool KnownPreset(const std::wstring& name) const { return name == kCustomName || FindPreset(name); }

    // A separate window, so it isn't in the image OBS Game Capture records.
    void CreatePanel(HINSTANCE instance) {
        // OBS Window and Display Capture see it like any other window. It used to be hidden from capture, which only
        // kept it out of the player's own screenshots: OBS captures the viewer window, not this one.
        panel_.SetSize(settings.panelWidth, settings.panelHeight);
        if (!panel_.Create(instance, hwnd_, static_cast<int>(kMaxPresetName), [this](pox::PanelCmd cmd, int index, float value) { OnPanel(cmd, index, value); })) return;
        SyncPanel();
        panel_.Show(settings.panelVisible);
    }

    // Shows the current settings on the panel, however they were changed.
    void SyncPanel() {
        pox::PanelState s;
        if (messageUntilMs_) {
            s.light = pox::PanelState::Light::Message;
            s.status = message_;
        } else if (source_ == Source::Layer) {
            s.light = pox::PanelState::Light::Live;
            s.status = producer_ == pox::Producer::Driver ? L"Live (driver)" : producer_ == pox::Producer::Compositor ? L"Live (compositor)" : L"Live (game)";
        } else if (source_ == Source::Mirror) {
            s.light = pox::PanelState::Light::Mirror;
            s.status = L"SteamVR mirror";
        } else {
            s.status = L"Waiting for a game";
        }

        s.game = game_.Name();
        s.gameSettings = usingGameSettings_;
        if (usingGameSettings_) {
            s.gameOrigin = GameOrigin();
            s.canResetGame = game_.HasOwnSettings();
        }
        s.custom = settings.presetName == kCustomName;
        s.preset = static_cast<int>(presets_.size());  // Custom is listed last
        for (size_t i = 0; i < presets_.size(); ++i) {
            const std::wstring& name = presets_[i].name;
            const wchar_t* key = !presets_[i].builtIn ? L"" : name == kOffName ? L"0" : name == L"Wide" ? L"1" : name == L"Narrow" ? L"2" : name == L"Mild" ? L"3" : L"4";
            s.presets.push_back({name, key});
            pox::PanelState::Choice& choice = s.presets.back();
            if (!presets_[i].builtIn) choice.tip = L"A preset you saved.";
            else if (name == kOffName) choice.tip = L"No steadying: the picture moves exactly like your head.", choice.suggestion = L"Only to compare.";
            else if (name == L"Mild") choice.tip = L"Steadies a little and cuts off the least. It follows quick turns closely.", choice.suggestion = L"For fast games, or to show as much as possible.";
            else if (name == L"Wide") choice.tip = L"Steadier than Mild, and still a wide view.", choice.suggestion = L"A good middle if Strong cuts off too much.";
            else if (name == L"Narrow") choice.tip = L"Steadier than Wide, and more zoomed in.", choice.suggestion = L"For calm games where you look at one thing for long.";
            else choice.tip = L"The steadiest. It cuts off the most and lags a little behind quick turns.", choice.suggestion = L"Start here. If you miss too much of the view, try Wide.";
            if (name == settings.presetName) s.preset = static_cast<int>(i);
        }
        s.presets.push_back({kCustomName, L"5", L"Your own values, with sliders.", L"Start from the preset you like best, then change one slider at a time."});
        const NamedPreset* active = FindPreset(settings.presetName);
        if (settings.presetName == kOffName) {
            s.presetHint = L"Your head movement, unchanged";
        } else {
            const pox::Params p = ActiveParams();
            wchar_t hint[80];
            swprintf_s(hint, L"Steady within %.3g\u00B0, crops %.3g\u00B0", p.deadZoneDeg, p.cropDeg);
            s.presetHint = hint;
        }
        s.canEditCopy = active && settings.presetName != kOffName;
        s.canDelete = active && !active->builtIn;
        if (s.custom) {
            for (size_t i = 0; i < presets_.size(); ++i)
                if (presets_[i].name != kOffName) s.startFrom.push_back(static_cast<int>(i));
            for (const SliderDef& d : kSliders) {
                wchar_t value[24];
                swprintf_s(value, d.format, settings.custom.*d.field);
                s.sliders.push_back({d.name, value, std::clamp(settings.custom.*d.field / d.most, 0.0f, 1.0f)});
            }
        }
        s.eye = settings.eye;
        s.bothEyes = settings.bothEyes;
        s.alignSeam = settings.alignSeam;
        s.undoVignette = settings.undoVignette;
        s.matchBlur = settings.matchBlur;
        s.upright = settings.keepUpright;
        s.symmetric = settings.symmetric;
        s.gamma = settings.gammaFix;
        s.fillEdges = settings.fillEdges;
        s.compositor = settings.compositorCapture;
        s.showOverlays = settings.showOverlays;
        s.mirrorFallback = settings.mirrorFallback;
        s.startWithSteamVR = settings.startWithSteamVR;
        s.fullscreen = fullscreen_;
        s.pictureHidden = aside_;
        for (const OutputSize& o : kOutputSizes) s.outputSizes.push_back({o.name, L""});
        s.outputSize = settings.outputSize;
        for (const FrameRate& r : kFrameRates) s.frameRates.push_back({r.name, L""});
        s.frameRate = FrameRateIndex(settings.frameRate);
        s.idle = settings.idle;
        s.idlePicture = settings.idlePicture.substr(settings.idlePicture.find_last_of(L"\\/") + 1);
        if (idlePictureBad_) s.idlePicture = L"Can't open " + s.idlePicture;
        DescribeUpdates(&s);
        panel_.Set(std::move(s));
    }

    // A message in the panel's status line for a few seconds.
    void SetStatus(const std::wstring& text) {
        message_ = text;
        messageUntilMs_ = GetTickCount64() + 4000;
        SyncPanel();
    }

    bool Confirm(const std::wstring& question) {
        if (!TestSettingsDir().empty()) return true;  // tests can't answer a dialog
        return MessageBoxW(panel_.hwnd(), question.c_str(), L"PukeFreeSpectator", MB_YESNO | MB_ICONQUESTION) == IDYES;
    }

    void SelectPreset(const std::wstring& name) {
        settings.presetName = name;
        UpdateTitle();
    }

    void SaveCustomAsPreset() {
        std::wstring name = panel_.Name();
        while (!name.empty() && iswspace(name.back())) name.pop_back();
        while (!name.empty() && iswspace(name.front())) name.erase(name.begin());
        if (name.empty()) {
            SetStatus(L"Type a preset name first");
            return;
        }
        if (name.find_first_of(L"[]=;") != std::wstring::npos) {
            SetStatus(L"Names can't have [ ] = ;");
            return;
        }
        if (_wcsicmp(name.c_str(), kCustomName) == 0) {
            SetStatus(L"That name is reserved");
            return;
        }
        const NamedPreset* existing = FindPreset(name);
        if (existing && existing->builtIn) {
            SetStatus(L"That's a built-in preset");
            return;
        }
        if (existing && !Confirm(L"Replace the preset \"" + existing->name + L"\"?")) return;
        const std::wstring stored = existing ? existing->name : name;
        WriteUserPreset(stored, settings.custom);
        ReloadPresets();
        SelectPreset(stored);
        panel_.ClearName();
        SetStatus(L"Saved preset: " + stored);
    }

    void DeleteCurrentPreset() {
        const NamedPreset* active = FindPreset(settings.presetName);
        if (!active || active->builtIn) return;
        const std::wstring name = active->name;
        if (!Confirm(L"Delete the preset \"" + name + L"\"?")) return;
        WritePrivateProfileSectionW(name.c_str(), nullptr, PresetsPath().c_str());
        ReloadPresets();
        SelectPreset(L"Strong");
        SetStatus(L"Deleted preset: " + name);
    }

    void OnPanel(pox::PanelCmd cmd, int index, float value) {
        using Cmd = pox::PanelCmd;
        const bool on = index != 0;
        switch (cmd) {
            case Cmd::Preset: settings.presetName = index >= 0 && index < static_cast<int>(presets_.size()) ? presets_[index].name : std::wstring(kCustomName); break;
            case Cmd::EditCopy:
                settings.custom = ActiveParams();
                settings.presetName = kCustomName;
                break;
            case Cmd::DeletePreset: DeleteCurrentPreset(); return;
            case Cmd::SavePreset: SaveCustomAsPreset(); return;
            case Cmd::BackToDefaults: settings.custom = kCustomDefaults; break;
            case Cmd::StartFrom:  // Custom takes that preset's values, to adjust from there
                if (index < 0 || index >= static_cast<int>(presets_.size()) || presets_[index].name == kOffName) return;
                settings.custom = presets_[index].params;
                settings.presetName = kCustomName;
                break;
            case Cmd::Slider: {
                if (index < 0 || index >= kSliderCount) return;
                const SliderDef& d = kSliders[index];
                settings.custom.*d.field = std::round(value * d.most / d.step) * d.step;
                break;
            }
            case Cmd::Eye: SetEye(index); break;
            case Cmd::BothEyes: settings.bothEyes = on; break;
            case Cmd::AlignSeam: settings.alignSeam = on; break;
            case Cmd::UndoVignette: settings.undoVignette = on; break;
            case Cmd::MatchBlur: settings.matchBlur = on; break;
            case Cmd::Upright:
                settings.keepUpright = on;
                stabilizer_.Reset();
                break;
            case Cmd::Symmetric: settings.symmetric = on; break;
            case Cmd::Gamma: settings.gammaFix = on; break;
            case Cmd::FillEdges: settings.fillEdges = on; break;
            case Cmd::Compositor:
                settings.compositorCapture = on;
                compositorPid_ = 0;
                break;
            case Cmd::ShowOverlays: settings.showOverlays = on; break;
            case Cmd::MirrorFallback: settings.mirrorFallback = on; break;
            case Cmd::StartWithSteamVR:
                settings.startWithSteamVR = on;
                registeredOn_ = 0;  // tell SteamVR
                if (on && !Installed()) SetStatus(L"Only an installed copy can");
                break;
            case Cmd::OutputSize: SetOutputSize(index); break;
            case Cmd::FrameRate: settings.frameRate = kFrameRates[std::clamp(index, 0, kFrameRateCount - 1)].perSecond; break;
            case Cmd::Idle:
                if (index == kIdlePicture && settings.idlePicture.empty()) {
                    PickIdlePicture();
                    return;
                }
                settings.idle = std::clamp(index, 0, 2);
                cleared_ = false;
                break;
            case Cmd::IdlePicture: PickIdlePicture(); return;
            case Cmd::Updates:
                settings.updates = std::clamp(index, 0, 2);
                if (settings.updates == kUpdateAutomatic) settings.triedUpdate.clear();
                if (settings.updates != kUpdateOff) updater_.Check(settings.updates == kUpdateAutomatic);
                break;
            case Cmd::UpdateNow: UpdateButton(); break;
            case Cmd::GameSettings: SetGameSettings(on); break;
            case Cmd::CopyGame: CopyGameSettings(); return;
            case Cmd::PasteGame: PasteGameSettings(); return;
            case Cmd::ResetGame: ResetGameSettings(); return;
            case Cmd::Fullscreen: ToggleFullscreen(); break;
            case Cmd::HidePicture: aside_ ? ComeBack() : StepAside(); break;
            case Cmd::Leaving:
                // Windows would pass the focus on to the picture, out of sight. The next window should have it.
                if (aside_) SetForegroundWindow(WindowBelow(panel_.hwnd()));
                return;
            case Cmd::Closed: settings.panelVisible = false; return;
            case Cmd::Resized:
                settings.panelWidth = index;
                settings.panelHeight = static_cast<int>(value);
                return;
            default: return;
        }
        UpdateTitle();
    }

    // The answer comes as kPicturePicked, once the player has chosen. Tests can't answer a dialog: they leave the path in a file.
    void PickIdlePicture() {
        // Not twice for a double click, nor while it's open: Windows disables the panel then. Waiting for the answer instead
        // would ignore clicks right after "Cancel", as that takes Windows up to half a second.
        const uint64_t now = GetTickCount64();
        if (now - askedForPictureMs_ < 1500 || !IsWindowEnabled(panel_.hwnd())) return;
        askedForPictureMs_ = now;
        if (const std::wstring test = TestSettingsDir(); !test.empty()) IdlePicturePicked(pox::IniText(test + L"\\pick.ini", L"pick", L"path"));
        else pox::AskForPicture(panel_.hwnd(), hwnd_, kPicturePicked);
    }
    void IdlePicturePicked(const std::wstring& path) {
        if (path.empty()) return;
        settings.idlePicture = path;
        settings.idle = kIdlePicture;
        idlePicture_.Unload();  // it may be the same file with something else in it
        idlePictureBad_ = false;
        cleared_ = false;
        UpdateTitle();
    }

    void SetEye(int eye) {
        if (settings.eye == eye) return;
        settings.eye = eye;
        stabilizer_.Reset();
    }

    void SetOutputSize(int index) {
        settings.outputSize = std::clamp(index, 0, kOutputSizeCount - 1);
        needResize_ = true;
        if (fullscreen_) return;  // done on the way out of it
        if (aside_) {
            Cloak(true);  // a maximized window comes back on the screen for a moment
            LockOrFreeSize();
            MoveOutOfSight();
            Cloak(false);
            return;
        }
        LockOrFreeSize();
        SizeWindowToOutput();
    }

    // With a fixed output size the player can't resize, maximize or snap the window; with "Window" they can. The picture area
    // stays as big as it was, though the frame changes.
    void LockOrFreeSize() {
        constexpr LONG_PTR kSizing = WS_THICKFRAME | WS_MAXIMIZEBOX;
        const bool lock = kOutputSizes[settings.outputSize].width != 0;
        if (lock && IsZoomed(hwnd_)) {
            ShowWindow(hwnd_, aside_ ? SW_SHOWNOACTIVATE : SW_RESTORE);
            if (aside_) GetWindowRect(hwnd_, &normal_);
        }
        const LONG_PTR style = GetWindowLongPtrW(hwnd_, GWL_STYLE), wanted = lock ? style & ~kSizing : style | kSizing;
        if (wanted == style) return;
        RECT before{}, after{}, window{};
        GetClientRect(hwnd_, &before);
        SetWindowLongPtrW(hwnd_, GWL_STYLE, wanted);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        GetClientRect(hwnd_, &after);
        GetWindowRect(hwnd_, &window);
        const int moreW = before.right - after.right, moreH = before.bottom - after.bottom;
        SetWindowPos(hwnd_, nullptr, 0, 0, window.right - window.left + moreW, window.bottom - window.top + moreH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (!aside_) return;
        normal_.right += moreW;
        normal_.bottom += moreH;
    }

    // With a fixed output size the window takes that size on the screen, pixel for pixel, or the largest of the same shape
    // that fits.
    //
    // This process isn't DPI aware, so Windows scales its window: at 125%, 1536x864 here is 1920x1080 on the screen. The
    // monitor's size with and without that scaling gives the factor. The frame is measured from the window itself:
    // AdjustWindowRect's idea of it differed a little, and each click shrank the window.
    void SizeWindowToOutput(bool onlyIfWrong = false) {
        if (!kOutputSizes[settings.outputSize].width) return;
        RECT work{}, window{};
        const SIZE size = OutputWindowSize(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), true, &work);
        GetWindowRect(hwnd_, &window);
        if (onlyIfWrong && window.right - window.left == size.cx && window.bottom - window.top == size.cy) return;
        // Keep it on the monitor: move it in if the new size would hang off the work area.
        const int x = std::clamp(window.left, work.left, std::max(work.left, work.right - size.cx));
        const int y = std::clamp(window.top, work.top, std::max(work.top, work.bottom - size.cy));
        SetWindowPos(hwnd_, nullptr, x, y, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // The window's size, frame included, for a picture of the fixed output size on that monitor.
    SIZE OutputWindowSize(HMONITOR monitor, bool mustFit, RECT* work) const {
        const OutputSize& out = kOutputSizes[settings.outputSize];
        MONITORINFO scaled{sizeof(scaled)}, real{sizeof(real)};
        GetMonitorInfoW(monitor, &scaled);
        {
            const DPI_AWARENESS_CONTEXT before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            GetMonitorInfoW(monitor, &real);
            SetThreadDpiAwarenessContext(before);
        }
        const int scaledW = scaled.rcMonitor.right - scaled.rcMonitor.left, realW = real.rcMonitor.right - real.rcMonitor.left;
        const double scale = scaledW > 0 && realW > 0 ? static_cast<double>(realW) / scaledW : 1.0;
        RECT window{}, client{};
        GetWindowRect(hwnd_, &window);
        GetClientRect(hwnd_, &client);
        const int frameW = (window.right - window.left) - client.right, frameH = (window.bottom - window.top) - client.bottom;
        *work = scaled.rcWork;
        wchar_t screenHeight[8] = {};  // tests: pretend the screen is this many pixels high
        if (GetEnvironmentVariableW(L"POX_VIEWER_TEST_SCREEN_HEIGHT", screenHeight, 8) > 0)
            work->bottom = std::min(work->bottom, work->top + static_cast<LONG>(_wtoi(screenHeight) / scale));
        double w = out.width / scale, h = out.height / scale;
        const double fit = mustFit ? std::min({1.0, (work->right - work->left - frameW) / w, (work->bottom - work->top - frameH) / h}) : 1.0;
        return {std::lround(w * fit) + frameW, std::lround(h * fit) + frameH};
    }

    // If the controls are behind the picture or another window, this brings them to the front.
    void TogglePanel() {
        settings.panelVisible = !panel_.Visible() || panel_.Covered();
        panel_.Show(settings.panelVisible);
    }

    // A reminder of T on the picture while the controls are closed, minimized or behind the picture.
    void UpdateHint() {
        const uint64_t now = GetTickCount64();
        if (now - hintCheckedMs_ < 200) return;
        hintCheckedMs_ = now;
        const auto behindPicture = [this] {
            const HWND front = panel_.InFront();
            return front == hwnd_ || IsChild(hwnd_, front) || hint_.Is(front);
        };
        hint_.Show(!aside_ && (!panel_.Visible() || panel_.Minimized() || behindPicture()));
    }

    // Loads the capture DLL into SteamVR's compositor once per SteamVR run, while this option is on, unless the capture
    // driver is doing the job. The driver hooks in as SteamVR starts, so a freshly started SteamVR gets 20 s for it
    // first; if it never comes (another headset, or the driver switched off), the DLL is the fallback. If the driver
    // stops later in the run, the DLL is loaded then.
    void LoadCompositorCapture() {
        if (!settings.compositorCapture || settings.showOverlays) return;
        // A viewer under test must never reach into the player's SteamVR: a test run once loaded its DLL into a live
        // session (beside the capture driver, which the test viewer can't see under its test names), and the game
        // stayed unstabilized until SteamVR was restarted.
        if (pox::UnderTest()) return;
        const uint64_t now = GetTickCount64();
        if (now - lastCompositorCheckMs_ < 2000) return;
        lastCompositorCheckMs_ = now;
        const DWORD pid = pox::FindCompositorProcess();
        if (!pid || pid == compositorPid_) return;
        if (pox::CaptureDriverActive()) return;
        if (pox::ProcessAgeMs(pid) < 20000) return;
        compositorPid_ = pid;
        if (pox::HasModule(pid, L"pox_compositor")) return;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring dll = path;
        dll = dll.substr(0, dll.find_last_of(L"\\/")) + L"\\pox_compositor.dll";
        pox::LoadIntoProcess(pid, dll);
    }

    bool LayerIsFresh() {
        pox::SharedHeader* h = mapping_.header();
        const LONG64 seq = h->latestSeq;
        if (seq != lastLayerSeq_) {
            lastLayerSeq_ = seq;
            lastLayerFrameMs_ = GetTickCount64();
        }
        return lastLayerFrameMs_ != 0 && GetTickCount64() - lastLayerFrameMs_ < kLayerFreshMs;
    }

    // Windows takes the device away when the graphics driver restarts or is updated; then everything is made anew, as for
    // another graphics card. If that fails (the driver may still be starting), the next try is half a second later.
    bool EnsureDevice(const LUID& luid) {
        const bool same = luid.LowPart == luid_.LowPart && luid.HighPart == luid_.HighPart;
        if (deviceReady_ && same && device_->GetDeviceRemovedReason() == S_OK) return true;
        const uint64_t now = GetTickCount64();
        if (!deviceReady_ && same && now - deviceTriedMs_ < 500) return false;
        deviceTriedMs_ = now;
        deviceReady_ = false;
        luid_ = luid;
        steamvr_.DropMirror();  // its textures belong to the old device
        rtvSrgb_.Reset();
        rtvRaw_.Reset();
        swapChain_.Reset();
        reader_ = {};
        renderer_ = {};
        idlePicture_.DropDevice();
        context_.Reset();
        device_.Reset();

        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) return false;
        if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_)))
            return false;
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 2;
        sc.Scaling = DXGI_SCALING_STRETCH;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(factory->CreateSwapChainForHwnd(device_.Get(), picture_, &sc, nullptr, nullptr, &swapChain_))) return false;
        rtssGuard_.Watch(swapChain_.Get());
        rtssGuard_.Tick();
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
        if (!reader_.Init(device_.Get(), adapter.Get()) || !renderer_.Init(device_.Get())) return false;
        deviceReady_ = true;
        needResize_ = true;
        cleared_ = false;
        return true;
    }

    bool EnsureTarget() {
        if (!needResize_ && rtvSrgb_) return true;
        rtvSrgb_.Reset();
        rtvRaw_.Reset();
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        const OutputSize& out = kOutputSizes[settings.outputSize];
        // A minimized window has no size, so keep the current buffers rather than losing the picture.
        RECT client{};
        GetClientRect(hwnd_, &client);
        const bool haveSize = out.width != 0 || (client.right > client.left && client.bottom > client.top);
        if (haveSize && FAILED(swapChain_->ResizeBuffers(0, out.width, out.height, DXGI_FORMAT_UNKNOWN, 0))) return false;
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        D3D11_TEXTURE2D_DESC d{};
        back->GetDesc(&d);
        width_ = d.Width;
        height_ = d.Height;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;  // linear light is encoded for the monitor here
        if (FAILED(device_->CreateRenderTargetView(back.Get(), &rv, &rtvSrgb_))) return false;
        rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;       // used by the gamma fix
        if (FAILED(device_->CreateRenderTargetView(back.Get(), &rv, &rtvRaw_))) return false;
        needResize_ = false;
        return true;
    }

    // No game to show: the window goes see-through or black, or shows the player's own picture. One that can't be read counts
    // as see-through. In fullscreen that's black instead, since an invisible window over the whole screen would only swallow
    // clicks.
    void ShowNothing() {
        SetSource(Source::None);
        RefreshNewSize();
        if (settings.idle != kIdlePicture) idlePicture_.Unload();
        const bool picture = settings.idle == kIdlePicture && idlePicture_.Load(settings.idlePicture);
        if (const bool bad = settings.idle == kIdlePicture && !picture; bad != idlePictureBad_) {
            idlePictureBad_ = bad;
            cleared_ = false;
            SyncPanel();
        }
        const bool show = fullscreen_ || settings.idle == kIdleBlack || picture;
        if (show && !EnsureAnyDevice()) {
            ShowPicture(false);
            return;
        }
        const bool next = picture && idlePicture_.Step();
        if ((!cleared_ || next || (picture && needResize_)) && deviceReady_ && EnsureTarget()) {
            // See-through has no alpha either: that's what OBS's Game Capture goes by, with "Allow Transparency" on.
            const float back[4] = {0, 0, 0, settings.idle == kIdleNothing ? 0.0f : 1.0f};
            context_->ClearRenderTargetView(rtvRaw_.Get(), back);
            if (picture) idlePicture_.Draw(device_.Get(), context_.Get(), rtvSrgb_.Get(), width_, height_);
            swapChain_->Present(1, 0);
            cleared_ = true;
        }
        ShowPicture(show);
    }
    // OBS's Window Capture needs two pictures of a window that got another size: the first only makes it prepare for that size,
    // the next one is taken at it. Without a game nothing in the window changes, so there was no next one, and OBS kept the old
    // size. So the window changes a few times then: it draws what it shows again, or if that's nothing, its title gets a
    // space at the end and loses it.
    void NewSize() {
        refreshes_ = 6;
        nextRefreshMs_ = GetTickCount64() + kRefreshMs;
    }
    void RefreshNewSize() {
        if (!refreshes_ || GetTickCount64() < nextRefreshMs_) return;
        nextRefreshMs_ = GetTickCount64() + kRefreshMs;
        --refreshes_;
        if (pictureShown_) cleared_ = false;
        else SetWindowTextW(hwnd_, (title_ + (refreshes_ % 2 ? L" " : L"")).c_str());
    }
    // The one there is, or else the first graphics card's.
    bool EnsureAnyDevice() {
        if (deviceReady_) return EnsureDevice(luid_);
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && SUCCEEDED(adapter->GetDesc1(&desc)) &&
               EnsureDevice(desc.AdapterLuid);
    }
    void ShowPicture(bool show) {
        if (show == pictureShown_) return;
        pictureShown_ = show;
        ShowWindow(picture_, show ? SW_SHOWNA : SW_HIDE);
    }

    void SetSource(Source s) {
        if (s == source_) return;
        source_ = s;
        stabilizer_.Reset();
        lastDisplayTime_ = 0;
        UpdateTitle();
    }

    void RenderLatest() {
        if (messageUntilMs_ && GetTickCount64() > messageUntilMs_) UpdateTitle();  // a temporary panel message has expired
        pox::SharedHeader* h = mapping_.header();
        const bool useLayer = !settings.showOverlays && LayerIsFresh();
        pox::FrameInfo info{};
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11ShaderResourceView* otherSrv = nullptr;
        // The pictures are the game's side's own, on loan until they're drawn: give them back however this ends.
        struct Loan {
            pox::CaptureReader& reader;
            ~Loan() { reader.Release(); }
        } loan{reader_};

        if (useLayer) {
            if (!EnsureDevice(h->adapterLuid)) return;
            pox::CaptureReader::Frame frame{};
            if (!reader_.Acquire(h, &frame)) return;
            SetSource(Source::Layer);
            if (h->producerPid != producerPid_) {  // say which source it is: the driver, the compositor DLL or a game
                producerPid_ = h->producerPid;
                producer_ = pox::ProducerKind(producerPid_);
                // Each source has its own pose space (a game's OpenXR space and LibOVR's differ by a yaw, measured
                // 71° once), so the stabilizer starts over rather than smoothing across the jump.
                stabilizer_.Reset();
                lastDisplayTime_ = 0;
                UpdateTitle();
            }
            info = frame.info;
            srv = frame.srv;
            if (settings.bothEyes && info.hasOther) otherSrv = frame.otherSrv;
        } else {
            if (!settings.showOverlays && !settings.mirrorFallback) {
                // Never show SteamVR's own view: let go of it and clear the picture.
                steamvr_.DropMirror();
                ShowNothing();
                return;
            }
            if (!steamvr_.TryConnect()) {
                ShowNothing();
                return;
            }
            LUID luid{};
            if (!steamvr_.AdapterLuid(&luid)) return;
            if (!EnsureDevice(luid)) return;
            if (!steamvr_.Connected() && !steamvr_.TryConnect()) return;  // a device change reconnects
            pox::SteamVrSource::Frame frame{};
            if (!steamvr_.Next(device_.Get(), context_.Get(), settings.eye, settings.bothEyes, settings.poseMode, &frame)) {
                if (!steamvr_.Connected()) ShowNothing();
                return;
            }
            SetSource(Source::Mirror);
            info = frame.info;
            srv = frame.srv;
            if (info.hasOther) otherSrv = frame.otherSrv;
        }
        if (!EnsureTarget() || width_ == 0 || height_ == 0) return;
        limiter_.Drawing();
        cleared_ = false;
        idlePicture_.Unload();

        const pox::Quat source = pox::Normalize({info.orientation[0], info.orientation[1], info.orientation[2], info.orientation[3]});
        // Time the smoothing by this window's refresh, not by source frames. A 90 Hz game shown on a 60 Hz monitor
        // arrives 11 or 22 ms apart here, and following those gaps would make the camera step unevenly on screen.
        LARGE_INTEGER counter, frequency;
        QueryPerformanceCounter(&counter);
        QueryPerformanceFrequency(&frequency);
        const int64_t nowNs = static_cast<int64_t>(static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart));
        const double dt = lastDisplayTime_ ? static_cast<double>(nowNs - lastDisplayTime_) * 1e-9 : -1.0;
        lastDisplayTime_ = nowNs;

        const bool stabilizing = settings.presetName != kOffName;
        const pox::Params params = ActiveParams();
        pox::Quat view = source;
        if (stabilizing) view = stabilizer_.Update(source, dt, params, settings.keepUpright);
        else stabilizer_.Reset();
        // POX_VIEWER_POSE_LOG=<file>: each frame's head pose and the view shown, to check the stabilizing itself.
        if (!poseLogChecked_) {
            poseLogChecked_ = true;
            wchar_t path[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"POX_VIEWER_POSE_LOG", path, MAX_PATH) > 0) _wfopen_s(&poseLog_, path, L"w");
        }
        if (poseLog_) {
            fprintf(poseLog_, "%.4f,%d,%d,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.4f\n", nowNs * 1e-9, static_cast<int>(source_), stabilizing ? 1 : 0,
                    source.x, source.y, source.z, source.w, view.x, view.y, view.z, view.w, dt);
            fflush(poseLog_);
        }

        const pox::TanFov sourceFov{info.tanLeft, info.tanRight, info.tanUp, info.tanDown};
        const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
        const pox::Mat3 sourceFromOutput = pox::ToMat3(pox::Mul(pox::Conj(source), view));

        pox::WarpRenderer::Eye main;
        main.srv = srv;
        main.fromOutput = sourceFromOutput;
        main.fov = sourceFov;
        main.uMax = info.uMax;
        main.vMax = info.vMax;
        // With both eyes, the view covers both, still seen from the main eye.
        pox::WarpRenderer::SecondEye second;
        if (source_ == Source::Layer) {
            // Each eye sees further to its own side, which says whose picture this is, also just after swapping eyes.
            const float lean = sourceFov.left + sourceFov.right;
            const int mainEye = std::fabs(lean) > 0.01f ? (lean > 0 ? 1 : 0) : settings.eye;
            main.lens = &steamvr_.Lens(mainEye);
            second.lens = &steamvr_.Lens(mainEye ^ 1);
        }
        pox::TanFov coveredFov = sourceFov;
        if (otherSrv) {
            const pox::EyeView& o = info.other;
            const pox::Quat other = pox::Normalize({o.orientation[0], o.orientation[1], o.orientation[2], o.orientation[3]});
            second.srv = otherSrv;
            second.fov = {o.tanLeft, o.tanRight, o.tanUp, o.tanDown};
            second.uMax = o.uMax;
            second.vMax = o.vMax;
            second.alignSeam = settings.alignSeam;
            second.undoVignette = settings.undoVignette;
            second.matchBlur = settings.matchBlur;
            coveredFov = pox::PlaceEyes(source, info.position, other, o.position, view, &main, &second);
        }
        const pox::TanFov outputFov = pox::ComputeOutputFov(coveredFov, params.cropDeg, settings.symmetric, aspect);

        if (log_) {
            const pox::Quat d = pox::Normalize(pox::Mul(pox::Conj(source), view));
            const float angle = 2.0f * std::atan2(std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z), std::fabs(d.w)) * 180.0f / pox::kPi;
            fprintf(log_, "%.4f,%.5f,%ls,%d,%llu,%.3f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n", GetTickCount64() * 0.001, dt, settings.presetName.c_str(), static_cast<int>(source_),
                    static_cast<unsigned long long>(info.fenceValue), angle, source.x, source.y, source.z, source.w, view.x, view.y, view.z, view.w);
            fflush(log_);
        }

        ID3D11RenderTargetView* rtv = settings.gammaFix ? rtvRaw_.Get() : rtvSrgb_.Get();
        renderer_.Render(context_.Get(), rtv, width_, height_, main, outputFov, settings.fillEdges, otherSrv ? &second : nullptr, [&] { reader_.MarkRead(); });
        reader_.Release();  // before Present, which waits for the monitor
        ShowPicture(true);
        swapChain_->Present(1, 0);
    }

    void UpdateTitle() {
        const wchar_t* status = source_ == Source::Layer    ? (producer_ == pox::Producer::Driver       ? L"overlay-free capture (driver)"
                                                               : producer_ == pox::Producer::Compositor ? L"overlay-free capture (compositor)"
                                                                                                        : L"overlay-free capture (game)")
                                : source_ == Source::Mirror ? (settings.showOverlays ? L"SteamVR mirror" : L"SteamVR mirror (no clean capture for this game)")
                                                            : (settings.mirrorFallback || settings.showOverlays ? L"waiting for SteamVR or a game" : L"waiting for a game");
        wchar_t title[200];
        swprintf_s(title, L"PukeFreeSpectator | %s | %s | T: controls", status, settings.presetName.c_str());
        title_ = title;
        SetWindowTextW(hwnd_, title);
        if (GetTickCount64() > messageUntilMs_) messageUntilMs_ = 0;  // a message has been shown long enough
        SyncPanel();
    }

    void ToggleFullscreen() {
        const bool fromPanel = panel_.Owns(GetForegroundWindow());
        if (aside_) ComeBack();
        if (!fullscreen_) {
            GetWindowRect(hwnd_, &windowed_);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPos(hwnd_, HWND_NOTOPMOST, windowed_.left, windowed_.top, windowed_.right - windowed_.left,
                         windowed_.bottom - windowed_.top, SWP_FRAMECHANGED);
            LockOrFreeSize();
            SizeWindowToOutput(true);
        }
        fullscreen_ = !fullscreen_;
        if (fromPanel) panel_.Raise();  // the picture has come to the front, over the button that was clicked
    }

    // ---- Minimizing ----
    //
    // Windows stops drawing a minimized window, and OBS then gets a black picture. So this window is never left minimized:
    // it moves past the edge of the screen instead, where Windows keeps drawing it. To the player it's the same: another
    // window comes to the front, and the taskbar button brings this one back. The controls stay where they are, and have a
    // button that does the same ("Hide picture").
    //
    // Out of sight the picture doesn't have to fit on the screen, so with a fixed output size it's always that big.

    static constexpr UINT kStepAside = WM_APP + 1, kPicturePicked = WM_APP + 2;

    void StepAside() {
        // Something else may have really minimized it (Win+D, another program): bring it back unseen first.
        const bool minimized = IsIconic(hwnd_);
        if (minimized) {
            Cloak(true);
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
        if (!aside_) {
            GetWindowRect(hwnd_, &normal_);
            if (GetForegroundWindow() == hwnd_) SetForegroundWindow(WindowBelow(hwnd_));
            aside_ = true;
            hint_.Show(false);
        }
        MoveOutOfSight();
        if (minimized) Cloak(false);
        SyncPanel();
    }

    void ComeBack() {
        aside_ = false;
        if (!MonitorFromRect(&normal_, MONITOR_DEFAULTTONULL)) {  // its monitor is gone
            RECT work{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            OffsetRect(&normal_, work.left - normal_.left, work.top - normal_.top);
        }
        // Below the controls while the player is using them, so that it doesn't cover them.
        const HWND above = panel_.Owns(GetForegroundWindow()) ? panel_.hwnd() : HWND_TOP;
        SetWindowPos(hwnd_, above, normal_.left, normal_.top, normal_.right - normal_.left, normal_.bottom - normal_.top, SWP_NOACTIVATE);
        if (!fullscreen_) SizeWindowToOutput(true);
        SyncPanel();
    }

    void MoveOutOfSight() {
        constexpr int kGap = 50;
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int right = left + GetSystemMetrics(SM_CXVIRTUALSCREEN), bottom = top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        // Windows scales the window for the monitor nearest to it, so stay near the same one: another could change the
        // size OBS gets.
        const HMONITOR home = MonitorFromRect(&normal_, MONITOR_DEFAULTTONEAREST);
        int width = normal_.right - normal_.left, height = normal_.bottom - normal_.top;
        if (kOutputSizes[settings.outputSize].width && !fullscreen_) {
            RECT work{};
            const SIZE whole = OutputWindowSize(home, false, &work);
            width = whole.cx;
            height = whole.cy;
        }
        const POINT spots[] = {{normal_.left, bottom + kGap}, {normal_.left, top - height - kGap}, {right + kGap, normal_.top}, {left - width - kGap, normal_.top}};
        POINT spot = spots[0];
        for (const POINT& p : spots) {
            const RECT there{p.x, p.y, p.x + width, p.y + height};
            if (MonitorFromRect(&there, MONITOR_DEFAULTTONEAREST) != home) continue;
            spot = p;
            break;
        }
        SetWindowPos(hwnd_, HWND_BOTTOM, spot.x, spot.y, width, height, SWP_NOACTIVATE);
    }

    // The window Windows would bring to the front if `window` were minimized, or the desktop.
    HWND WindowBelow(HWND window) const {
        for (HWND h = GetWindow(window, GW_HWNDNEXT); h; h = GetWindow(h, GW_HWNDNEXT)) {
            if (!IsWindowVisible(h) || IsIconic(h) || h == hwnd_ || GetWindowTextLengthW(h) == 0) continue;
            if (GetWindowLongPtrW(h, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) continue;
            DWORD cloaked = 0;  // e.g. on another virtual desktop
            if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
            return h;
        }
        return GetShellWindow();
    }

    void Cloak(bool on) {
        const BOOL value = on ? TRUE : FALSE;
        DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &value, sizeof(value));
    }

    void OnKey(WPARAM key) {
        switch (key) {
            case '0': settings.presetName = kOffName; break;
            case '1': settings.presetName = L"Wide"; break;
            case '2': settings.presetName = L"Narrow"; break;
            case '3': settings.presetName = L"Mild"; break;
            case '4': settings.presetName = L"Strong"; break;
            case '5': settings.presetName = kCustomName; break;
            case 'T': TogglePanel(); return;
            case 'V': settings.showOverlays = !settings.showOverlays; break;
            case 'M': settings.mirrorFallback = !settings.mirrorFallback; break;
            case 'C': settings.compositorCapture = !settings.compositorCapture; compositorPid_ = 0; break;
            case 'U': settings.keepUpright = !settings.keepUpright; stabilizer_.Reset(); break;
            case 'E': SetEye(settings.eye ^ 1); break;
            case 'D': settings.bothEyes = !settings.bothEyes; break;
            case 'S': settings.symmetric = !settings.symmetric; break;
            case 'G': settings.gammaFix = !settings.gammaFix; break;
            case 'B': settings.fillEdges = !settings.fillEdges; break;
            case 'X': SetGameSettings(!usingGameSettings_); break;
            case 'P':
                settings.poseMode = settings.poseMode == pox::MirrorPoseMode::Latest ? pox::MirrorPoseMode::RenderPose : pox::MirrorPoseMode::Latest;
                break;
            case 'F': ToggleFullscreen(); break;
            case VK_ESCAPE: DestroyWindow(hwnd_); return;
            default: return;
        }
        UpdateTitle();
    }

    // The mouse is the main window's business.
    static LRESULT CALLBACK PictureProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        return msg == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(hwnd, msg, wp, lp);
    }
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_SIZE:
                if (self && wp == SIZE_MINIMIZED) {
                    PostMessageW(hwnd, kStepAside, 0, 0);  // once Windows is done minimizing it
                } else if (self) {
                    self->needResize_ = true;
                    self->NewSize();
                    SetWindowPos(self->picture_, nullptr, 0, 0, LOWORD(lp), HIWORD(lp), SWP_NOZORDER | SWP_NOACTIVATE);
                    self->hint_.Follow();
                }
                return 0;
            case WM_MOVE:
                if (self) self->hint_.Follow();
                return 0;
            case WM_SYSCOMMAND:
                // Windows maximizes even a window without that button if another program asks for it.
                if (self && kOutputSizes[self->settings.outputSize].width && ((wp & 0xFFF0) == SC_MAXIMIZE || (wp & 0xFFF0) == SC_SIZE)) return 0;
                if (!self || (wp & 0xFFF0) != SC_MINIMIZE) return DefWindowProcW(hwnd, msg, wp, lp);
                // The taskbar button also sends this when the window is in front. If it's still in front while out of
                // sight, because no other window would take over, the player wants it back.
                self->aside_ ? self->ComeBack() : self->StepAside();
                return 0;
            case kStepAside:
                if (self && (self->aside_ || IsIconic(hwnd))) self->StepAside();
                return 0;
            case kPicturePicked:
                if (const std::unique_ptr<std::wstring> path(reinterpret_cast<std::wstring*>(lp)); self && path) self->IdlePicturePicked(*path);
                return 0;
            case WM_DISPLAYCHANGE:
                if (self && self->aside_) PostMessageW(hwnd, kStepAside, 0, 0);  // the edge of the screen may have moved
                return DefWindowProcW(hwnd, msg, wp, lp);
            case WM_ACTIVATE:
                // When the controls are minimized or closed, Windows passes their focus on to this window. That's not the player
                // asking for the picture.
                if (self && self->aside_ && LOWORD(wp) != WA_INACTIVE && !HIWORD(wp) &&
                    !(lp && reinterpret_cast<HWND>(lp) == self->panel_.hwnd() && (self->panel_.Minimized() || !self->panel_.Visible())))
                    self->ComeBack();
                return DefWindowProcW(hwnd, msg, wp, lp);
            case WM_GETMINMAXINFO:
                DefWindowProcW(hwnd, msg, wp, lp);
                // Windows keeps a window from being bigger than the screen, which out of sight it may have to be.
                if (self && self->aside_) reinterpret_cast<MINMAXINFO*>(lp)->ptMaxTrackSize = {16384, 16384};
                return 0;
            case WM_EXITSIZEMOVE:  // dragged to a monitor with another scaling or room, it needs another size
                if (self && !self->fullscreen_ && !self->aside_) self->SizeWindowToOutput(true);
                if (self) self->NewSize();  // another scaling changes the size on the screen, without a WM_SIZE
                return 0;
            case WM_KEYDOWN:
                if (self) self->OnKey(wp);
                return 0;
            case WM_DESTROY:
                if (self) {
                    self->running_ = false;
                    self->panel_.Close();
                }
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    std::vector<NamedPreset> presets_;
    pox::ControlPanel panel_;
    pox::SettingsHint hint_;
    uint64_t hintCheckedMs_ = 0;
    std::wstring message_;
    uint64_t messageUntilMs_ = 0;
    FILE* log_ = nullptr;
    DWORD gamePid_ = 0;                // the game being shown
    pox::GameProfile game_;            // and its settings, if it has any
    bool usingGameSettings_ = false;   // `settings` holds this game's; the general ones wait in general_
    pox::GameLook general_, savedLook_;
    pox::IniLines savedSettings_;
    uint64_t lastGameCheckMs_ = 0;
    HANDLE oneViewer_ = nullptr;
    bool launchedBySteamVR_ = false;
    bool closedWithSteamVR_ = false;
    pox::Updater updater_;
    pox::Updater::Status shownUpdate_;  // what the panel says
    bool installWhenReady_ = false;     // the player clicked "Update"
    uint64_t busyMs_ = GetTickCount64();  // when a game or SteamVR last needed the viewer
    std::function<void()> afterClosing_;
    bool sawSteamVR_ = false;
    int registeredOn_ = 0;  // the SteamVR connection the viewer last registered on
    uint64_t lastSteamVRCheckMs_ = 0;
    DWORD compositorPid_ = 0;
    uint64_t lastCompositorCheckMs_ = 0;
    bool cleared_ = false;  // what's shown without a game is drawn
    pox::IdlePicture idlePicture_;
    bool idlePictureBad_ = false;  // it can't be read
    uint64_t askedForPictureMs_ = 0;
    HWND hwnd_ = nullptr, picture_ = nullptr;  // the window, and the picture in it
    bool pictureShown_ = false;
    bool running_ = true;
    bool fullscreen_ = false;
    bool needResize_ = true;
    static constexpr uint64_t kRefreshMs = 100;
    int refreshes_ = 0;  // still to come, after a new size
    uint64_t nextRefreshMs_ = 0;
    std::wstring title_;
    RECT windowed_{};
    bool aside_ = false;  // out of sight, which is what minimizing does here
    RECT normal_{};       // where it was before that
    UINT width_ = 0, height_ = 0;
    LUID luid_{};                 // the graphics card the device is on, or was last tried on
    bool deviceReady_ = false;    // the device and everything made with it are there
    uint64_t deviceTriedMs_ = 0;  // when making them was last tried
    int64_t lastDisplayTime_ = 0;
    LONG64 lastLayerSeq_ = 0;
    uint64_t lastLayerFrameMs_ = 0;
    Source source_ = Source::None;
    DWORD producerPid_ = 0;                          // who sent the newest captured frame
    pox::Producer producer_ = pox::Producer::None;
    pox::RtssGuard rtssGuard_;
    pox::FrameLimiter limiter_;
    pox::SharedMapping mapping_;
    pox::CaptureReader reader_;
    pox::SteamVrSource steamvr_;
    pox::WarpRenderer renderer_;
    pox::Stabilizer stabilizer_;
    bool poseLogChecked_ = false;
    FILE* poseLog_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11RenderTargetView> rtvSrgb_;
    ComPtr<ID3D11RenderTargetView> rtvRaw_;
};

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // After an update, the viewer from before it saves its settings and closes first.
    if (const wchar_t* after = wcsstr(GetCommandLineW(), L"--after-update=")) {
        if (HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(_wtoi(after + 15)))) {
            WaitForSingleObject(old, 15000);
            CloseHandle(old);
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);  // for the picture decoders
    std::function<void()> afterClosing;
    {
        Viewer viewer;
        if (!viewer.Create(instance, GetCommandLineW())) return 1;
        viewer.Run();
        afterClosing = viewer.AfterClosing();
    }
    if (afterClosing) afterClosing();
    return 0;
}
