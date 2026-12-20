// Stabilized desktop view of a VR game, with a floating control panel that's hidden from capture.
// Keys: 0 off, 1 Wide, 2 Narrow, 3 Mild, 4 Strong, 5 Custom, T control panel, V overlays, M mirror fallback,
// C compositor capture, U keep upright, E swap main eye, D both eyes, S symmetric FOV, G gamma fix, B blur-fill edges,
// P mirror pose mode, F fullscreen, Esc quit.
//
// Capture sources. Overlay-free frames come from the OpenXR layer (OpenXR games) or from pox_compositor.dll, which
// the viewer loads into SteamVR's compositor (any SteamVR game). SteamVR's mirror is optional and off by default: it
// doesn't stabilize properly and includes overlays and the SteamVR interface.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <commctrl.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "../common/process_name.h"
#include "../common/shared.h"
#include "../common/stabilizer.h"
#include "../compositor/load_into_compositor.h"
#include "capture_reader.h"
#include "rtss_guard.h"
#include "steamvr_source.h"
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
constexpr OutputSize kOutputSizes[] = {{L"Match the window", 0, 0}, {L"1280 x 720", 1280, 720}, {L"1920 x 1080", 1920, 1080}, {L"2560 x 1440", 2560, 1440}};
constexpr int kOutputSizeCount = static_cast<int>(sizeof(kOutputSizes) / sizeof(kOutputSizes[0]));

struct NamedPreset {
    std::wstring name;
    pox::Params params;
    bool builtIn;
};

enum ControlId {
    kIdPreset = 2000,
    kIdEditCopy,
    kIdDeletePreset,
    kIdEyeLeft,
    kIdEyeRight,
    kIdBothEyes,
    kIdAlignSeam,
    kIdUndoVignette,
    kIdUpright,
    kIdSymmetric,
    kIdGamma,
    kIdFillEdges,
    kIdShowOverlays,
    kIdMirrorFallback,
    kIdCompositor,
    kIdOutputSize,
    kIdFullscreen,
    kIdStatus,
    kIdCustomHeading,
    kIdBackToDefaults,
    kIdNameLabel,
    kIdName,
    kIdSavePreset,
    kIdSliderLabelFirst = 2100,
    kIdSliderFirst = 2110,
};

// Tests point this at their own folder, so they can't touch real settings.
std::wstring TestSettingsDir() {
    wchar_t dir[MAX_PATH] = {};
    return GetEnvironmentVariableW(L"POX_VIEWER_TEST_DIR", dir, MAX_PATH) > 0 ? std::wstring(dir) : std::wstring();
}

std::wstring SettingsDir() {
    std::wstring out = TestSettingsDir();
    if (!out.empty()) return out;
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw))) {
        out = std::wstring(raw) + L"\\pox-vr-tools";
        CoTaskMemFree(raw);
        CreateDirectoryW(out.c_str(), nullptr);
    }
    return out;
}
std::wstring SettingsPath() { return SettingsDir() + L"\\viewer.ini"; }
std::wstring PresetsPath() { return SettingsDir() + L"\\presets.ini"; }

// These settings files hold text, so fractional values are stored in hundredths.
int Hundredths(float v) { return static_cast<int>(v * 100.0f + 0.5f); }

struct Settings {
    std::wstring presetName = L"Strong";
    pox::Params custom = kCustomDefaults;
    bool keepUpright = false;
    bool symmetric = true;
    bool showOverlays = false;
    bool gammaFix = false;
    bool fillEdges = true;  // blurred mirror image instead of black past the captured picture
    bool mirrorFallback = false;
    bool compositorCapture = true;
    bool panelVisible = true;
    int outputSize = 0;
    int eye = 0;            // the main (dominant) eye
    bool bothEyes = true;   // the other eye fills what the main eye can't see
    bool alignSeam = true;  // line the eyes up at the join
    bool undoVignette = true;  // undo a game's own edge darkening (when measured), so the join doesn't show
    pox::MirrorPoseMode poseMode = pox::MirrorPoseMode::RenderPose;
};

Settings LoadSettings() {
    Settings s;
    const std::wstring path = SettingsPath();
    auto read = [&](const wchar_t* key, int fallback) { return static_cast<int>(GetPrivateProfileIntW(L"viewer", key, fallback, path.c_str())); };
    wchar_t name[kMaxPresetName + 2] = {};
    if (GetPrivateProfileStringW(L"viewer", L"presetName", L"", name, static_cast<DWORD>(kMaxPresetName + 2), path.c_str()) > 0) {
        s.presetName = name;
    } else {
        // Settings from before named presets stored a number.
        constexpr const wchar_t* kOldNames[] = {L"Off", L"Wide", L"Narrow", L"Mild", L"Strong"};
        const int old = read(L"preset", 4);
        s.presetName = kOldNames[std::clamp(old, 0, 4)];
    }
    auto readCustom = [&](const wchar_t* key, float fallback) { return static_cast<float>(read(key, Hundredths(fallback))) / 100.0f; };
    s.custom.smoothOutside = readCustom(L"customOutside", s.custom.smoothOutside);
    s.custom.smoothInsidePct = readCustom(L"customInside", s.custom.smoothInsidePct);
    s.custom.deadZoneDeg = readCustom(L"customDeadZone", s.custom.deadZoneDeg);
    s.custom.cropDeg = readCustom(L"customCrop", s.custom.cropDeg);
    s.keepUpright = read(L"keepUpright", s.keepUpright) != 0;
    s.symmetric = read(L"symmetric", s.symmetric) != 0;
    s.showOverlays = read(L"showOverlays", s.showOverlays) != 0;
    s.gammaFix = read(L"gammaFix", s.gammaFix) != 0;
    s.fillEdges = read(L"fillEdges", s.fillEdges) != 0;
    s.mirrorFallback = read(L"useMirror", s.mirrorFallback) != 0;
    s.compositorCapture = read(L"compositorCapture", s.compositorCapture) != 0;
    s.panelVisible = read(L"panelVisible", s.panelVisible) != 0;
    s.outputSize = std::clamp(read(L"outputSize", s.outputSize), 0, kOutputSizeCount - 1);
    s.eye = read(L"eye", s.eye) ? 1 : 0;
    s.bothEyes = read(L"bothEyes", s.bothEyes) != 0;
    s.alignSeam = read(L"alignSeam", s.alignSeam) != 0;
    s.undoVignette = read(L"undoVignette", s.undoVignette) != 0;
    s.poseMode = read(L"mirrorPoseLatest", 0) ? pox::MirrorPoseMode::Latest : pox::MirrorPoseMode::RenderPose;
    return s;
}

void SaveSettings(const Settings& s) {
    const std::wstring path = SettingsPath();
    auto write = [&](const wchar_t* key, int value) { WritePrivateProfileStringW(L"viewer", key, std::to_wstring(value).c_str(), path.c_str()); };
    WritePrivateProfileStringW(L"viewer", L"presetName", s.presetName.c_str(), path.c_str());
    write(L"customOutside", Hundredths(s.custom.smoothOutside));
    write(L"customInside", Hundredths(s.custom.smoothInsidePct));
    write(L"customDeadZone", Hundredths(s.custom.deadZoneDeg));
    write(L"customCrop", Hundredths(s.custom.cropDeg));
    write(L"keepUpright", s.keepUpright);
    write(L"symmetric", s.symmetric);
    write(L"showOverlays", s.showOverlays);
    write(L"gammaFix", s.gammaFix);
    write(L"fillEdges", s.fillEdges);
    write(L"useMirror", s.mirrorFallback);
    write(L"compositorCapture", s.compositorCapture);
    write(L"panelVisible", s.panelVisible);
    write(L"outputSize", s.outputSize);
    write(L"eye", s.eye);
    write(L"bothEyes", s.bothEyes);
    write(L"alignSeam", s.alignSeam);
    write(L"undoVignette", s.undoVignette);
    write(L"mirrorPoseLatest", s.poseMode == pox::MirrorPoseMode::Latest);
    // Settings from earlier versions.
    for (const wchar_t* old : {L"preset", L"mirrorFallback", L"poseMode"}) WritePrivateProfileStringW(L"viewer", old, nullptr, path.c_str());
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
    // A Unicode file keeps names with accents intact; Windows only keeps writing Unicode if the file starts that way.
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
            const unsigned char bom[2] = {0xFF, 0xFE};
            fwrite(bom, 1, 2, f);
            fclose(f);
        }
    }
    auto write = [&](const wchar_t* key, float value) { WritePrivateProfileStringW(name.c_str(), key, std::to_wstring(Hundredths(value)).c_str(), path.c_str()); };
    write(L"outside", params.smoothOutside);
    write(L"inside", params.smoothInsidePct);
    write(L"deadZone", params.deadZoneDeg);
    write(L"crop", params.cropDeg);
}

enum class Source { None, Layer, Mirror };

// Sliders use whole-number positions, scaled to each setting's range.
struct SliderDef {
    const wchar_t* name;
    const wchar_t* unit;
    float pox::Params::*field;
    float scale;  // setting = position / scale
    int maxPosition;
};
constexpr int kSliderCount = 4;
const SliderDef kSliders[kSliderCount] = {
    {L"Dead zone (bigger holds steadier)", L"deg", &pox::Params::deadZoneDeg, 10.0f, 300},
    {L"Follow inside dead zone (lower holds steadier)", L"%", &pox::Params::smoothInsidePct, 100.0f, 500},
    {L"Follow outside dead zone (lower holds steadier)", L"", &pox::Params::smoothOutside, 10.0f, 1000},
    {L"FOV crop (bigger hides edges)", L"deg", &pox::Params::cropDeg, 10.0f, 350},
};

class Viewer {
public:
    Settings settings = LoadSettings();

    bool Create(HINSTANCE instance) {
        rtssGuard_.Init();  // before the main window exists, so OBS can't attach first
        ReloadPresets();
        if (!FindPreset(settings.presetName) && settings.presetName != kCustomName) settings.presetName = L"Strong";  // e.g. a deleted preset
        WNDCLASSW wc{};
        wc.lpfnWndProc = &Viewer::WndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"PoxVrViewer";
        RegisterClassW(&wc);
        RECT r{0, 0, 1280, 720};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"pox-vr-tools", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, this);
        if (!hwnd_) return false;
        ShowWindow(hwnd_, SW_SHOW);
        wchar_t logPath[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"POX_VIEWER_LOG", logPath, MAX_PATH) > 0 && _wfopen_s(&log_, logPath, L"w") == 0 && log_)
            fputs("tick,dt,preset,source,frame,angleDeg,sx,sy,sz,sw,vx,vy,vz,vw\n", log_);
        if (!mapping_.Open()) {
            MessageBoxW(hwnd_, L"Could not open shared memory. A different version of the layer may be running.", L"pox-vr-tools", MB_ICONERROR);
            return false;
        }
        CreatePanel(instance);
        UpdateTitle();
        return true;
    }

    int Run() {
        MSG msg{};
        while (running_) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) running_ = false;
                // Shortcut keys keep working while a panel control has focus, except when typing a name.
                if (msg.message == WM_KEYDOWN && panel_ && (msg.hwnd == panel_ || IsChild(panel_, msg.hwnd)) && msg.hwnd != GetDlgItem(panel_, kIdName) && IsShortcut(msg.wParam)) {
                    OnKey(msg.wParam);
                    continue;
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
            if (source_ != Source::Mirror) WaitForSingleObject(mapping_.event(), 16);
            else Sleep(1);  // mirror frames have no event to wait on
            LoadCompositorCapture();
            RenderLatest();
        }
        steamvr_.Shutdown();
        SaveSettings(settings);
        return 0;
    }

private:
    static bool IsShortcut(WPARAM key) {
        return (key >= '0' && key <= '5') || key == 'T' || key == 'V' || key == 'M' || key == 'C' || key == 'U' || key == 'E' || key == 'D' || key == 'S' || key == 'G' || key == 'B' || key == 'P' || key == 'F' ||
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

    HWND AddControl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, panel_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        return c;
    }

    // A separate window, so it isn't in the image OBS Game Capture records.
    void CreatePanel(HINSTANCE instance) {
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
        InitCommonControlsEx(&icc);
        WNDCLASSW wc{};
        wc.lpfnWndProc = &Viewer::PanelProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"PoxVrControls";
        RegisterClassW(&wc);
        constexpr int kWidth = 300, kRow = 22;
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
        RECT main{};
        GetWindowRect(hwnd_, &main);
        panel_ = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"pox-vr-tools controls", style, main.right + 8, main.top, kWidth + 16, 400, hwnd_, nullptr, instance, this);
        if (!panel_) return;
        // Also keeps this window out of OBS Window and Display Capture. Tests can turn this off to photograph the layout.
        wchar_t capturable[4] = {};
        if (GetEnvironmentVariableW(L"POX_VIEWER_TEST_CAPTURABLE_PANEL", capturable, 4) == 0) SetWindowDisplayAffinity(panel_, WDA_EXCLUDEFROMCAPTURE);

        int y = 10;
        AddControl(L"STATIC", L"Preset:", 0, 12, y + 3, 42, 18, 0);
        AddControl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 56, y, kWidth - 68, 240, kIdPreset);
        y += 28;
        AddControl(L"BUTTON", L"Edit a copy", BS_PUSHBUTTON, 56, y, 104, 24, kIdEditCopy);
        AddControl(L"BUTTON", L"Delete preset", BS_PUSHBUTTON, 166, y, 122, 24, kIdDeletePreset);
        y += 34;
        AddControl(L"BUTTON", L"Main (dominant) eye", BS_GROUPBOX, 10, y, kWidth - 20, 18 + 4 * kRow + 6, 0);
        y += 20;
        AddControl(L"BUTTON", L"Left", BS_AUTORADIOBUTTON | WS_GROUP, 22, y, 90, kRow - 2, kIdEyeLeft);
        AddControl(L"BUTTON", L"Right", BS_AUTORADIOBUTTON, 122, y, 90, kRow - 2, kIdEyeRight);
        y += kRow;
        AddControl(L"BUTTON", L"Other eye fills the side", BS_AUTOCHECKBOX | WS_GROUP, 22, y, kWidth - 44, kRow - 2, kIdBothEyes);
        y += kRow;
        AddControl(L"BUTTON", L"Line up the eyes at the join", BS_AUTOCHECKBOX, 22, y, kWidth - 44, kRow - 2, kIdAlignSeam);
        y += kRow;
        AddControl(L"BUTTON", L"Undo the game's edge darkening", BS_AUTOCHECKBOX, 22, y, kWidth - 44, kRow - 2, kIdUndoVignette);
        y += kRow + 14;
        const struct {
            const wchar_t* label;
            int id;
        } checks[] = {
            {L"Keep the horizon level", kIdUpright},
            {L"Symmetric view", kIdSymmetric},
            {L"Gamma fix (if too dark or washed out)", kIdGamma},
            {L"Blur-fill the black edges", kIdFillEdges},
            {L"Capture any game through SteamVR", kIdCompositor},
            {L"Show overlays (uses SteamVR's mirror)", kIdShowOverlays},
            {L"Use SteamVR's mirror if there's no clean capture", kIdMirrorFallback},
        };
        for (const auto& c : checks) {
            AddControl(L"BUTTON", c.label, BS_AUTOCHECKBOX, 12, y, kWidth - 24, kRow - 2, c.id);
            y += kRow;
        }
        y += 6;
        AddControl(L"STATIC", L"Output size (for OBS):", 0, 12, y + 3, 120, 18, 0);
        HWND combo = AddControl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 134, y, kWidth - 146, 160, kIdOutputSize);
        for (const OutputSize& s : kOutputSizes) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.name));
        y += 30;
        AddControl(L"BUTTON", L"Fullscreen", BS_PUSHBUTTON, 12, y, 90, 24, kIdFullscreen);
        y += 32;
        AddControl(L"STATIC", L"", SS_LEFT, 12, y, kWidth - 24, 18, kIdStatus);
        y += 24;
        panelBaseHeight_ = y;

        // Custom section: shown below the rest while Custom is selected.
        AddControl(L"BUTTON", L"Custom", BS_GROUPBOX, 10, y, kWidth - 20, 20 + kSliderCount * 50 + 62, kIdCustomHeading);
        y += 20;
        for (int i = 0; i < kSliderCount; ++i) {
            AddControl(L"STATIC", L"", 0, 22, y, kWidth - 44, 18, kIdSliderLabelFirst + i);
            HWND slider = AddControl(TRACKBAR_CLASSW, L"", TBS_NOTICKS | TBS_HORZ, 16, y + 18, kWidth - 32, 28, kIdSliderFirst + i);
            SendMessageW(slider, TBM_SETRANGEMIN, FALSE, 0);
            SendMessageW(slider, TBM_SETRANGEMAX, FALSE, kSliders[i].maxPosition);
            y += 50;
        }
        AddControl(L"BUTTON", L"Back to defaults", BS_PUSHBUTTON, 22, y, 120, 24, kIdBackToDefaults);
        y += 32;
        AddControl(L"STATIC", L"Name:", 0, 22, y + 4, 36, 18, kIdNameLabel);
        HWND name = AddControl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 60, y, 118, 22, kIdName);
        SendMessageW(name, EM_SETLIMITTEXT, kMaxPresetName, 0);
        AddControl(L"BUTTON", L"Save as preset", BS_PUSHBUTTON, 184, y - 1, 104, 24, kIdSavePreset);
        y += 34;
        panelFullHeight_ = y;

        RebuildPresetList();
        SyncPanel();
        if (settings.panelVisible) ShowWindow(panel_, SW_SHOWNOACTIVATE);
    }

    void RebuildPresetList() {
        HWND combo = GetDlgItem(panel_, kIdPreset);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (const NamedPreset& p : presets_) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p.name.c_str()));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kCustomName));
    }

    void SetChecked(int id, bool on) {
        SendDlgItemMessageW(panel_, id, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    void UpdateSliderLabel(int i) {
        wchar_t text[120];
        swprintf_s(text, L"%s: %.2f %s", kSliders[i].name, settings.custom.*kSliders[i].field, kSliders[i].unit);
        SetDlgItemTextW(panel_, kIdSliderLabelFirst + i, text);
    }

    void SyncSliders() {
        for (int i = 0; i < kSliderCount; ++i) {
            SendDlgItemMessageW(panel_, kIdSliderFirst + i, TBM_SETPOS, TRUE, static_cast<LPARAM>(settings.custom.*kSliders[i].field * kSliders[i].scale + 0.5f));
            UpdateSliderLabel(i);
        }
    }

    // Shows the current settings on the panel, however they were changed.
    void SyncPanel() {
        if (!panel_) return;
        const bool custom = settings.presetName == kCustomName;
        int index = static_cast<int>(presets_.size());  // Custom is listed last
        for (size_t i = 0; i < presets_.size(); ++i) {
            if (presets_[i].name == settings.presetName) index = static_cast<int>(i);
        }
        SendDlgItemMessageW(panel_, kIdPreset, CB_SETCURSEL, index, 0);
        const NamedPreset* active = FindPreset(settings.presetName);
        EnableWindow(GetDlgItem(panel_, kIdEditCopy), active && settings.presetName != kOffName);
        EnableWindow(GetDlgItem(panel_, kIdDeletePreset), active && !active->builtIn);
        SetChecked(kIdEyeLeft, settings.eye == 0);
        SetChecked(kIdEyeRight, settings.eye == 1);
        SetChecked(kIdBothEyes, settings.bothEyes);
        SetChecked(kIdAlignSeam, settings.alignSeam);
        EnableWindow(GetDlgItem(panel_, kIdAlignSeam), settings.bothEyes);
        SetChecked(kIdUndoVignette, settings.undoVignette);
        EnableWindow(GetDlgItem(panel_, kIdUndoVignette), settings.bothEyes);
        SetChecked(kIdUpright, settings.keepUpright);
        SetChecked(kIdSymmetric, settings.symmetric);
        SetChecked(kIdGamma, settings.gammaFix);
        SetChecked(kIdFillEdges, settings.fillEdges);
        SetChecked(kIdCompositor, settings.compositorCapture);
        SetChecked(kIdShowOverlays, settings.showOverlays);
        SetChecked(kIdMirrorFallback, settings.mirrorFallback);
        SendDlgItemMessageW(panel_, kIdOutputSize, CB_SETCURSEL, settings.outputSize, 0);

        // The Custom section only appears in Custom mode; the window grows to fit it.
        SyncSliders();
        RECT r{0, 0, 300, custom ? panelFullHeight_ : panelBaseHeight_};
        AdjustWindowRectEx(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW);
        SetWindowPos(panel_, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void SetStatus(const std::wstring& text, bool isMessage = true) {
        if (!panel_) return;
        SetDlgItemTextW(panel_, kIdStatus, text.c_str());
        messageUntilMs_ = isMessage ? GetTickCount64() + 4000 : 0;
    }

    bool Confirm(const std::wstring& question) {
        if (!TestSettingsDir().empty()) return true;  // tests can't answer a dialog
        return MessageBoxW(panel_, question.c_str(), L"pox-vr-tools", MB_YESNO | MB_ICONQUESTION) == IDYES;
    }

    void SelectPreset(const std::wstring& name) {
        settings.presetName = name;
        UpdateTitle();
    }

    void SaveCustomAsPreset() {
        wchar_t raw[kMaxPresetName + 2] = {};
        GetDlgItemTextW(panel_, kIdName, raw, static_cast<int>(kMaxPresetName + 2));
        std::wstring name = raw;
        while (!name.empty() && iswspace(name.back())) name.pop_back();
        while (!name.empty() && iswspace(name.front())) name.erase(name.begin());
        if (name.empty()) {
            SetStatus(L"Type a name for the preset first");
            return;
        }
        if (name.find_first_of(L"[]=;") != std::wstring::npos) {
            SetStatus(L"Names can't contain [ ] = or ;");
            return;
        }
        if (_wcsicmp(name.c_str(), kCustomName) == 0) {
            SetStatus(L"That name is reserved");
            return;
        }
        const NamedPreset* existing = FindPreset(name);
        if (existing && existing->builtIn) {
            SetStatus(L"That name belongs to a built-in preset");
            return;
        }
        if (existing && !Confirm(L"Replace the preset \"" + existing->name + L"\"?")) return;
        const std::wstring stored = existing ? existing->name : name;
        WriteUserPreset(stored, settings.custom);
        ReloadPresets();
        RebuildPresetList();
        SelectPreset(stored);
        SetDlgItemTextW(panel_, kIdName, L"");
        SetStatus(L"Saved preset: " + stored);
    }

    void DeleteCurrentPreset() {
        const NamedPreset* active = FindPreset(settings.presetName);
        if (!active || active->builtIn) return;
        const std::wstring name = active->name;
        if (!Confirm(L"Delete the preset \"" + name + L"\"?")) return;
        WritePrivateProfileSectionW(name.c_str(), nullptr, PresetsPath().c_str());
        ReloadPresets();
        RebuildPresetList();
        SelectPreset(L"Strong");
        SetStatus(L"Deleted preset: " + name);
    }

    void OnSliderMoved(HWND slider) {
        for (int i = 0; i < kSliderCount; ++i) {
            if (GetDlgItem(panel_, kIdSliderFirst + i) != slider) continue;
            const auto position = SendMessageW(slider, TBM_GETPOS, 0, 0);
            settings.custom.*kSliders[i].field = static_cast<float>(position) / kSliders[i].scale;
            UpdateSliderLabel(i);
        }
    }

    void OnPanelCommand(int id, int code) {
        const bool checked = SendDlgItemMessageW(panel_, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
        switch (id) {
            case kIdPreset: {
                if (code != CBN_SELCHANGE) return;
                const int index = static_cast<int>(SendDlgItemMessageW(panel_, kIdPreset, CB_GETCURSEL, 0, 0));
                settings.presetName = index >= 0 && index < static_cast<int>(presets_.size()) ? presets_[index].name : std::wstring(kCustomName);
                break;
            }
            case kIdEditCopy:
                settings.custom = ActiveParams();
                settings.presetName = kCustomName;
                break;
            case kIdDeletePreset: DeleteCurrentPreset(); return;
            case kIdBackToDefaults: settings.custom = kCustomDefaults; break;
            case kIdSavePreset: SaveCustomAsPreset(); return;
            case kIdEyeLeft: SetEye(0); break;
            case kIdEyeRight: SetEye(1); break;
            case kIdBothEyes: settings.bothEyes = checked; break;
            case kIdAlignSeam: settings.alignSeam = checked; break;
            case kIdUndoVignette: settings.undoVignette = checked; break;
            case kIdUpright:
                settings.keepUpright = checked;
                stabilizer_.Reset();
                break;
            case kIdSymmetric: settings.symmetric = checked; break;
            case kIdGamma: settings.gammaFix = checked; break;
            case kIdFillEdges: settings.fillEdges = checked; break;
            case kIdCompositor:
                settings.compositorCapture = checked;
                compositorPid_ = 0;
                break;
            case kIdShowOverlays: settings.showOverlays = checked; break;
            case kIdMirrorFallback: settings.mirrorFallback = checked; break;
            case kIdOutputSize:
                if (code != CBN_SELCHANGE) return;
                SetOutputSize(static_cast<int>(SendDlgItemMessageW(panel_, kIdOutputSize, CB_GETCURSEL, 0, 0)));
                break;
            case kIdFullscreen: ToggleFullscreen(); break;
            default: return;
        }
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
        // The window shows a fixed picture stretched to fit, so give it the same shape.
        const OutputSize& out = kOutputSizes[settings.outputSize];
        if (out.width && !fullscreen_) {
            RECT client{};
            GetClientRect(hwnd_, &client);
            client.bottom = client.top + MulDiv(client.right - client.left, out.height, out.width);
            AdjustWindowRect(&client, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(hwnd_, nullptr, 0, 0, client.right - client.left, client.bottom - client.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void TogglePanel() {
        if (!panel_) return;
        settings.panelVisible = !IsWindowVisible(panel_);
        ShowWindow(panel_, settings.panelVisible ? SW_SHOWNOACTIVATE : SW_HIDE);
    }

    static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_COMMAND:
                if (self) self->OnPanelCommand(LOWORD(wp), HIWORD(wp));
                return 0;
            case WM_HSCROLL:
                if (self && lp) self->OnSliderMoved(reinterpret_cast<HWND>(lp));
                return 0;
            case WM_CLOSE:
                if (self) self->settings.panelVisible = false;
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    // Loads the capture DLL into SteamVR's compositor once per SteamVR run, while this option is on, unless the capture
    // driver is doing the job. The driver hooks in as SteamVR starts, so a freshly started SteamVR gets 20 s for it
    // first; if it never comes (another headset, or the driver switched off), the DLL is the fallback. If the driver
    // stops later in the run, the DLL is loaded then.
    void LoadCompositorCapture() {
        if (!settings.compositorCapture || settings.showOverlays) return;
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

    bool EnsureDevice(const LUID& luid) {
        if (device_ && luid.LowPart == luid_.LowPart && luid.HighPart == luid_.HighPart) return true;
        steamvr_.Shutdown();
        rtvSrgb_.Reset();
        rtvRaw_.Reset();
        swapChain_.Reset();
        reader_ = {};
        renderer_ = {};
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
        if (FAILED(factory->CreateSwapChainForHwnd(device_.Get(), hwnd_, &sc, nullptr, nullptr, &swapChain_))) return false;
        rtssGuard_.Watch(swapChain_.Get());
        rtssGuard_.Tick();
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
        if (!reader_.Init(device_.Get(), adapter.Get()) || !renderer_.Init(device_.Get())) return false;
        luid_ = luid;
        needResize_ = true;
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

        if (useLayer) {
            if (!EnsureDevice(h->adapterLuid)) return;
            pox::CaptureReader::Frame frame{};
            if (!reader_.Next(h, &frame)) return;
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
                // Never show SteamVR's own view: drop any connection and clear the picture.
                steamvr_.Shutdown();
                SetSource(Source::None);
                if (!cleared_ && device_ && EnsureTarget()) {
                    const float black[4] = {0, 0, 0, 1};
                    context_->ClearRenderTargetView(rtvRaw_.Get(), black);
                    swapChain_->Present(1, 0);
                    cleared_ = true;
                }
                return;
            }
            if (!steamvr_.TryConnect()) {
                SetSource(Source::None);
                return;
            }
            LUID luid{};
            if (!steamvr_.AdapterLuid(&luid)) return;
            if (!EnsureDevice(luid)) return;
            if (!steamvr_.Connected() && !steamvr_.TryConnect()) return;  // a device change reconnects
            pox::SteamVrSource::Frame frame{};
            if (!steamvr_.Next(device_.Get(), context_.Get(), settings.eye, settings.poseMode, &frame)) {
                if (!steamvr_.Connected()) SetSource(Source::None);
                return;
            }
            SetSource(Source::Mirror);
            info = frame.info;
            srv = frame.srv;
        }
        if (!EnsureTarget() || width_ == 0 || height_ == 0) return;
        cleared_ = false;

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
        renderer_.Render(context_.Get(), rtv, width_, height_, main, outputFov, settings.fillEdges, otherSrv ? &second : nullptr);
        swapChain_->Present(1, 0);
    }

    void UpdateTitle() {
        const wchar_t* status = source_ == Source::Layer    ? (producer_ == pox::Producer::Driver       ? L"overlay-free capture (driver)"
                                                               : producer_ == pox::Producer::Compositor ? L"overlay-free capture (compositor)"
                                                                                                        : L"overlay-free capture (game)")
                                : source_ == Source::Mirror ? (settings.showOverlays ? L"SteamVR mirror" : L"SteamVR mirror (no clean capture for this game)")
                                                            : (settings.mirrorFallback || settings.showOverlays ? L"waiting for SteamVR or a game" : L"waiting for a game");
        wchar_t title[200];
        swprintf_s(title, L"pox-vr-tools | %s | %s | T: controls", status, settings.presetName.c_str());
        SetWindowTextW(hwnd_, title);
        if (panel_) {
            // Don't overwrite a message the panel is still showing.
            if (!messageUntilMs_ || GetTickCount64() > messageUntilMs_) {
                SetDlgItemTextW(panel_, kIdStatus, status);
                messageUntilMs_ = 0;
            }
            SyncPanel();
        }
    }

    void ToggleFullscreen() {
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
        }
        fullscreen_ = !fullscreen_;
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
            case 'P':
                settings.poseMode = settings.poseMode == pox::MirrorPoseMode::Latest ? pox::MirrorPoseMode::RenderPose : pox::MirrorPoseMode::Latest;
                break;
            case 'F': ToggleFullscreen(); break;
            case VK_ESCAPE: DestroyWindow(hwnd_); return;
            default: return;
        }
        UpdateTitle();
    }

    // With a fixed output size the picture is stretched to the window, so hold the window to its shape.
    void KeepOutputShape(WPARAM edge, RECT* rect) {
        const OutputSize& out = kOutputSizes[settings.outputSize];
        if (!out.width) return;
        RECT frame{0, 0, 0, 0};
        AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
        const int frameW = frame.right - frame.left, frameH = frame.bottom - frame.top;
        const int clientW = rect->right - rect->left - frameW, clientH = rect->bottom - rect->top - frameH;
        if (edge == WMSZ_TOP || edge == WMSZ_BOTTOM) {
            rect->right = rect->left + MulDiv(clientH, out.width, out.height) + frameW;
        } else {
            const int newH = MulDiv(clientW, out.height, out.width) + frameH;
            if (edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) rect->top = rect->bottom - newH;
            else rect->bottom = rect->top + newH;
        }
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_SIZE:
                if (self) self->needResize_ = true;
                return 0;
            case WM_SIZING:
                if (self) self->KeepOutputShape(wp, reinterpret_cast<RECT*>(lp));
                return TRUE;
            case WM_KEYDOWN:
                if (self) self->OnKey(wp);
                return 0;
            case WM_DESTROY:
                if (self) self->running_ = false;
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    std::vector<NamedPreset> presets_;
    HWND panel_ = nullptr;
    int panelBaseHeight_ = 400, panelFullHeight_ = 400;
    uint64_t messageUntilMs_ = 0;
    FILE* log_ = nullptr;
    DWORD compositorPid_ = 0;
    uint64_t lastCompositorCheckMs_ = 0;
    bool cleared_ = false;
    HWND hwnd_ = nullptr;
    bool running_ = true;
    bool fullscreen_ = false;
    bool needResize_ = true;
    RECT windowed_{};
    UINT width_ = 0, height_ = 0;
    LUID luid_{};
    int64_t lastDisplayTime_ = 0;
    LONG64 lastLayerSeq_ = 0;
    uint64_t lastLayerFrameMs_ = 0;
    Source source_ = Source::None;
    DWORD producerPid_ = 0;                          // who sent the newest captured frame
    pox::Producer producer_ = pox::Producer::None;
    pox::RtssGuard rtssGuard_;
    pox::SharedMapping mapping_;
    pox::CaptureReader reader_;
    pox::SteamVrSource steamvr_;
    pox::WarpRenderer renderer_;
    pox::Stabilizer stabilizer_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11RenderTargetView> rtvSrgb_;
    ComPtr<ID3D11RenderTargetView> rtvRaw_;
};

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    Viewer viewer;
    if (!viewer.Create(instance)) return 1;
    return viewer.Run();
}
