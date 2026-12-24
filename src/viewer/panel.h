// The controls panel: a dark window of cards, switches and one-click choices, drawn here rather than with Windows'
// own controls. It knows nothing about the viewer: it's given a PanelState to show and reports what was clicked.
//
// Drawn with Direct2D in software into a bitmap, never through a swap chain: OBS Game Capture and RivaTuner hook
// Present, and must only ever find the viewer's own. Sharp at any display scale: the window is per-monitor DPI aware even
// though the rest of the process isn't. Works from the keyboard too: Tab, Space or Enter, and the arrows on a slider.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")

namespace pox {

enum class PanelCmd {
    None, Preset, EditCopy, DeletePreset, Eye, BothEyes, AlignSeam, UndoVignette, Upright, Symmetric, Gamma, FillEdges,
    Compositor, ShowOverlays, MirrorFallback, OutputSize, Fullscreen, Slider, BackToDefaults, SavePreset, Closed,
    GameSettings, CopyGame, PasteGame, StartWithSteamVR, StartFrom, MatchBlur, ResetGame, Tab, Resized, FrameRate,
    Updates, UpdateNow, Idle, IdlePicture, HidePicture, Leaving,
};

struct PanelState {
    struct Choice {
        std::wstring name;
        std::wstring key;  // its shortcut key, if any
        std::wstring tip, suggestion;
        bool operator==(const Choice&) const = default;
    };
    struct SliderState {
        std::wstring name, value;
        float position = 0;  // 0 to 1
        bool operator==(const SliderState&) const = default;
    };
    enum class Light { Waiting, Live, Mirror, Message };

    Light light = Light::Waiting;
    std::wstring status;
    std::wstring game;          // the running game's name, if it's known
    bool gameSettings = false;  // showing its own settings rather than the general ones
    std::wstring gameOrigin;    // where the game's own settings come from
    bool canResetGame = false;  // the player has changed them, so they can be put back
    std::vector<Choice> presets;
    int preset = 0;
    std::wstring presetHint;
    bool canEditCopy = false, canDelete = false, custom = false;
    std::vector<SliderState> sliders;  // shown while `custom`
    std::vector<int> startFrom;        // presets (indexes into `presets`) whose values Custom can start from
    int eye = 0;
    bool bothEyes = false, alignSeam = false, undoVignette = false, matchBlur = false;
    bool upright = false, symmetric = false, gamma = false, fillEdges = false;
    bool compositor = false, showOverlays = false, mirrorFallback = false, fullscreen = false, startWithSteamVR = false;
    bool pictureHidden = false;  // out of sight; OBS still gets it
    std::vector<Choice> outputSizes;
    int outputSize = 0;
    std::vector<Choice> frameRates;  // the first is for no limit
    int frameRate = 0;
    int idle = 0;                // without a game: 0 transparent, 1 black, 2 a picture
    std::wstring idlePicture;    // that picture's name
    int updates = 0;             // 0 install them, 1 only say so, 2 don't look
    std::wstring updateStatus;   // the version, and what's known about a newer one
    std::wstring updateButton;   // empty while there's nothing to click
    bool updateWaiting = false;  // a newer version can be installed
    bool canUpdate = false;      // this copy was installed, not built here
    bool operator==(const PanelState&) const = default;
};

// Calls about the controls' window must be made in real pixels. Windows does that by itself while handling its messages, but the
// viewer also calls in from its own code, which runs DPI-unaware, where every position would be scaled twice.
struct RealPixels {
    DPI_AWARENESS_CONTEXT before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RealPixels() = default;
    RealPixels(const RealPixels&) = delete;
    ~RealPixels() { SetThreadDpiAwarenessContext(before); }
};

class ControlPanel {
public:
    // What was clicked: a choice's index, a switch's new state (0 or 1) or a slider's index and position (0 to 1).
    // Resized: the width and height to give SetSize the next time. Leaving: this window is in front, and about to be hidden
    // or minimized.
    using Handler = std::function<void(PanelCmd cmd, int index, float value)>;

    ~ControlPanel() {
        if (editFont_) DeleteObject(editFont_);
        if (editBrush_) DeleteObject(editBrush_);
        ReleaseBitmap();
    }

    // The size the player gave it, in units of 1/96 inch; a height of 0 fits what's in it. Before Create.
    void SetSize(int width, int height) {
        if (width) width_ = std::clamp(static_cast<float>(width), kMinWidth, kMaxWidth);
        wantedHeight_ = height ? std::max(static_cast<float>(height), kMinHeight) : 0;
    }

    // Opens beside `beside`, but is a window of its own: with its own place on the taskbar, and minimized by itself.
    bool Create(HINSTANCE instance, HWND beside, int maxNameLength, Handler handler) {
        handler_ = std::move(handler);
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf())) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()))))
            return false;
        const auto format = [&](float size, DWRITE_FONT_WEIGHT weight, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) {
            if (FAILED(dwrite_->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &out))) return false;
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            Microsoft::WRL::ComPtr<IDWriteInlineObject> dots;
            const DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(out.Get(), &dots))) out->SetTrimming(&trim, dots.Get());
            return true;
        };
        if (!format(13, DWRITE_FONT_WEIGHT_NORMAL, body_) || !format(13, DWRITE_FONT_WEIGHT_SEMI_BOLD, strong_) ||
            !format(11.5f, DWRITE_FONT_WEIGHT_NORMAL, small_) || !format(12, DWRITE_FONT_WEIGHT_SEMI_BOLD, heading_) ||
            !format(10.5f, DWRITE_FONT_WEIGHT_NORMAL, keycap_) || !format(12, DWRITE_FONT_WEIGHT_NORMAL, tipFont_))
            return false;
        tipFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        tipFont_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

        WNDCLASSW wc{};
        wc.lpfnWndProc = &ControlPanel::Proc;
        wc.hInstance = instance;
        wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));  // viewer.rc
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"PoxVrControls";
        RegisterClassW(&wc);
        const RealPixels real;
        // It belongs to a window nobody sees. Without an owner, Windows could give it to a program that asks for the viewer's
        // main window: the installers close the viewer that way, and would only close this.
        owner_ = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
        hwnd_ = CreateWindowExW(kExStyle, wc.lpszClassName, L"PukeFreeSpectator controls", kStyle, 0, 0, 100, 100, owner_, nullptr, instance, this);
        if (hwnd_) {
            // A dark title bar in the panel's own colour (Windows 11; Windows 10 just gets the dark one).
            const BOOL dark = TRUE;
            const COLORREF caption = ToColorref(kBack), captionText = ToColorref(kMuted);
            DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            DwmSetWindowAttribute(hwnd_, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
            DwmSetWindowAttribute(hwnd_, 36 /* DWMWA_TEXT_COLOR */, &captionText, sizeof(captionText));
            edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd_, nullptr, instance, nullptr);
            SendMessageW(edit_, EM_SETLIMITTEXT, maxNameLength, 0);
            SetWindowLongPtrW(edit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            editProc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ControlPanel::EditProc)));
            editBrush_ = CreateSolidBrush(ToColorref(kControl));
            // Beside the viewer, or at the screen's right edge if there's no room there.
            RECT o{};
            GetWindowRect(beside, &o);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(beside, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowPos(hwnd_, nullptr, o.right + 8, o.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            dpi_ = static_cast<float>(GetDpiForWindow(hwnd_));
            const int width = OuterSize(Px(width_), 0).cx;
            if (o.right + 8 + width > mi.rcWork.right)
                SetWindowPos(hwnd_, nullptr, std::max(mi.rcWork.left, mi.rcWork.right - width - 8), std::max(o.top, mi.rcWork.top), 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            dpi_ = static_cast<float>(GetDpiForWindow(hwnd_));
            MakeEditFont();
        }
        return hwnd_ != nullptr;
    }

    HWND hwnd() const { return hwnd_; }
    bool Owns(HWND h) const { return hwnd_ && (h == hwnd_ || IsChild(hwnd_, h)); }
    bool IsNameBox(HWND h) const { return edit_ && h == edit_; }
    bool Visible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    bool Minimized() const { return IsIconic(hwnd_); }
    void Show(bool on) {
        if (!hwnd_) return;
        if (!on && GetForegroundWindow() == hwnd_) handler_(PanelCmd::Leaving, 0, 0);
        ShowWindow(hwnd_, on ? SW_SHOWNOACTIVATE : SW_HIDE);
        if (on) Raise();
    }
    void Raise() {
        if (Visible()) SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    // The window at its middle: this one, or what covers it.
    HWND InFront() const {
        const RealPixels real;
        RECT r{};
        GetWindowRect(hwnd_, &r);
        return WindowFromPoint({(r.left + r.right) / 2, (r.top + r.bottom) / 2});
    }
    bool Covered() const { return Minimized() || !Owns(InFront()); }
    // Along with the viewer.
    void Close() {
        if (owner_) DestroyWindow(owner_);
        owner_ = nullptr;
    }

    std::wstring Name() const {
        wchar_t text[256] = {};
        GetWindowTextW(edit_, text, 256);
        return text;
    }
    void ClearName() { SetWindowTextW(edit_, L""); }
    // Enter, Esc and Tab in the name box. True if the key was used.
    bool OnNameKey(WPARAM key) {
        if (key == VK_RETURN) handler_(PanelCmd::SavePreset, 0, 0);
        else if (key == VK_ESCAPE) SetFocus(hwnd_);
        else if (key == VK_TAB) {
            SetFocus(hwnd_);
            focus_ = {PanelCmd::SavePreset, 0};
            keyboard_ = true;
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else return false;
        return true;
    }

    void Set(PanelState state) {
        if (!hwnd_ || (shown_ && state == state_)) return;
        const RealPixels real;
        state_ = std::move(state);
        Arrange();
        if (!shown_) {
            for (const Item& i : items_)
                if (i.kind == Kind::Switch) slide_[i.cmd] = i.on ? 1.0f : 0.0f;  // no animation the first time
            shown_ = true;
        }
        for (const Item& i : items_)
            if (i.kind == Kind::Switch && slide_[i.cmd] != (i.on ? 1.0f : 0.0f)) SetTimer(hwnd_, kSlideTimer, 15, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

private:
    static constexpr float kMinWidth = 344, kMaxWidth = 600, kMinHeight = 200, kMargin = 12, kPad = 12, kGap = 10, kRow = 33, kChip = 31, kTab = 36;
    static constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME | WS_CLIPCHILDREN;
    static constexpr DWORD kExStyle = WS_EX_APPWINDOW;  // on the taskbar, though it has an owner
    static constexpr UINT_PTR kSlideTimer = 1, kTipTimer = 2;
    static constexpr UINT kTipDelayMs = 500;
    static constexpr UINT kTestFindItem = WM_APP + 41;  // tests: where is item (cmd | index << 8)? Answers in client pixels.
    static constexpr UINT kTestShowTip = WM_APP + 42;   // tests: show that item's tip now. 1: it has one, 2: with a suggestion. For
                                                        // item None: is a tip showing?
    static constexpr UINT32 kBack = 0x121418, kCard = 0x1B1E25, kControl = 0x272B34, kHover = 0x323743, kText = 0xE9EBEF, kMuted = 0x9AA2B0,
                            kFaint = 0x6B7383, kAccent = 0x5FE3A1, kOnAccent = 0x0B2417, kAmber = 0xF2B84B, kDanger = 0xF58A8C;

    using Id = std::pair<PanelCmd, int>;

    // What a setting does, in words that need no other setting explained first, and what to pick.
    struct Tip {
        std::wstring what, suggestion;
    };
    Tip TipFor(Id id) const {
        const bool first = id.second == 0;
        switch (id.first) {
            case PanelCmd::GameSettings:
                if (first) return {L"The settings for every game that doesn't have its own.", L"Set these to what you like in most games."};
                return {L"Settings for this game only. Other games don't notice.", L"Use it when one game needs something different. X swaps between the two, to compare."};
            case PanelCmd::HidePicture:
                if (state_.pictureHidden) return {L"Brings the picture back on your screen.", L""};
                return {L"Takes the picture off your screen. OBS keeps getting it.", L"Use it when the picture is in your way, on a small screen for example."};
            case PanelCmd::Fullscreen: return {L"Fills your screen with the picture, or puts it back in its window. F does the same. If the picture covers these controls, T brings them back.", L""};
            case PanelCmd::ResetGame: return {L"Drops your changes for this game: back to its ready-made settings, or to the general ones if it has none.", L""};
            case PanelCmd::CopyGame: return {L"Copies this game's settings as text, to send to someone.", L""};
            case PanelCmd::PasteGame: return {L"Uses settings someone sent you. Copy their text first. It says itself which game it's for.", L""};
            case PanelCmd::Preset:
                if (id.second >= 0 && id.second < static_cast<int>(state_.presets.size())) return {state_.presets[id.second].tip, state_.presets[id.second].suggestion};
                return {};
            case PanelCmd::EditCopy: return {L"Opens this preset's values in Custom, where you can change them. The preset itself stays as it is.", L""};
            case PanelCmd::StartFrom: return {L"Loads this preset's values into the sliders below.", L""};
            case PanelCmd::BackToDefaults: return {L"Puts the four sliders back to what they first were, the same as Strong.", L""};
            case PanelCmd::SavePreset: return {L"Keeps these four sliders as a preset, under the name on the left.", L""};
            case PanelCmd::Slider:
                switch (id.second) {
                    case 0: return {L"How far you can turn your head before the view really follows. Smaller movements hardly show.", L"3\u00B0 to 8\u00B0, as in the presets."};
                    case 1: return {L"How fast the view drifts after your head during those small movements.", L"0.5% to 3%, as in the presets. At 0 the view stays put until you turn further."};
                    case 2: return {L"How quickly the view catches up once you turn further than the dead zone.", L"About 50 for fast games, 5 to 15 for calm ones."};
                    default: return {L"How much is cut off the edges. That's the room the view has to stay still while your head moves.",
                                     L"Two to three times the dead zone. With less you see more, and the blur-fill shows more often."};
                }
            case PanelCmd::Upright: return {L"Keeps the picture straight when you tilt your head sideways.", L"On if tilting bothers your viewers. Off if you lean on purpose, like around corners."};
            case PanelCmd::BothEyes:
                return {L"One eye sees less toward the nose. This fills that side with the other eye's picture, for a wider view.",
                        L"On, together with Symmetric view. Turn it off if things close to you look bent at the side."};
            case PanelCmd::AlignSeam: return {L"Shifts the other eye's picture so that things meet where the two eyes join.", L"On."};
            case PanelCmd::UndoVignette: return {L"Some games darken the edges of each eye. This evens that out, so you don't see where the two eyes join.", L"On."};
            case PanelCmd::MatchBlur:
                return {L"Some games draw the edges of each eye blurred. This blurs the other eye as much where the two join.",
                        L"Off, unless things look doubled there: sharp on one side, smeared on the other."};
            case PanelCmd::Symmetric:
                return {L"Shows as much to the left as to the right, and as much up as down, so that straight ahead is in the middle.",
                        L"On, together with Other eye fills the side. If that one is off, turn this off too, or it cuts away a lot of the view."};
            case PanelCmd::FillEdges: return {L"When you turn fast, the view can reach past what the game drew. This fills that part with a blur instead of black.", L"On."};
            case PanelCmd::Gamma: return {L"Corrects a picture that's much darker or paler than in the headset.", L"Off, unless the picture looks wrong."};
            case PanelCmd::Eye: return {L"The eye whose picture is used for most of the view.", L"The one you aim with, so that sights line up for your viewers too."};
            case PanelCmd::OutputSize:
                if (first) return {L"The picture is as big as you make the window. Drag its edges to resize it.", L"Fine for watching on your own screen."};
                return {L"Always draws at this size, so that OBS gets a steady picture. The window takes that size too, and can't be resized.", L"The size you stream or record at."};
            case PanelCmd::FrameRate:
                if (first) return {L"Draws every picture the game makes. Takes the most from the graphics card.", L"Only for watching on a screen faster than 60 Hz. For a 60 fps stream, 60."};
                return {L"Draws at most this many pictures a second, evenly spaced. Fewer leaves more of the graphics card for the game.",
                        L"The frame rate you stream or record at, so 60 for most."};
            case PanelCmd::Idle:
                if (first) return {L"You see through the window, and OBS shows what's below it in your sources. In fullscreen it's black.", L"If you have a waiting screen in OBS: put it below this window there."};
                if (id.second == 1) return {L"The window is black.", L"If you don't want to see what's behind the window."};
                return {L"Shows a picture or GIF of yours, whole, with black around it if its shape is different.", L"The easiest waiting screen: OBS needs nothing else. 16:9 fills most outputs."};
            case PanelCmd::IdlePicture: return {L"Picks another picture: PNG, JPEG, GIF, BMP or WebP. If you move or delete the file, it's gone here too.", L""};
            case PanelCmd::Compositor: return {L"Captures games that don't use OpenXR too, without menus or overlays in the picture.", L"On."};
            case PanelCmd::ShowOverlays: return {L"Shows SteamVR's own mirror instead, with its menus and overlays. It can't be steadied well.", L"Off, unless viewers should see the overlays."};
            case PanelCmd::MirrorFallback: return {L"Uses SteamVR's mirror when a game can't be captured directly. It can't be steadied well.", L"On only if a game shows no picture otherwise."};
            case PanelCmd::StartWithSteamVR: return {L"SteamVR opens this viewer when it starts.", L"On, so you can't forget it."};
            case PanelCmd::Updates:
                if (first) return {L"Looks for a new version when the viewer opens, and installs it before a game starts. If SteamVR opened the viewer, it waits until SteamVR closes. Windows asks you to allow it.", L"This one, so that you always have the latest fixes."};
                if (id.second == 1) return {L"Looks for a new version when the viewer opens, and only tells you here.", L"If you want to choose when to update."};
                return {L"Never looks by itself. You can still check with the button.", L"Only if this PC has no internet."};
            case PanelCmd::UpdateNow: return {L"Checks GitHub for a new version, or installs the one it found. The viewer closes and opens again, so the picture is gone for a few seconds.", L""};
            case PanelCmd::Tab:
                if (first) return {L"How the picture looks. These settings can be different for each game.", L""};
                return {L"Your main eye, the output size, the frame rate, what shows without a game, the capture and updates. The same for every game.", L""};
            default: return {};
        }
    }

    enum class Kind { Card, Heading, Text, Status, Tab, Chip, Switch, Button, Slider, NameBox };
    struct Item {
        Kind kind;
        D2D1_RECT_F r{};
        PanelCmd cmd = PanelCmd::None;
        int index = 0;
        std::wstring label, key;
        bool on = false, enabled = true;
    };

    static COLORREF ToColorref(UINT32 rgb) { return RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255); }
    static D2D1_COLOR_F Mix(UINT32 a, UINT32 b, float t) {
        const auto part = [&](int shift) { return ((a >> shift & 255) * (1 - t) + (b >> shift & 255) * t) / 255.0f; };
        return {part(16), part(8), part(0), 1};
    }
    int Px(float dip) const { return static_cast<int>(std::lround(dip * dpi_ / 96)); }
    SIZE OuterSize(int w, int h) const {
        RECT r{0, 0, w, h};
        AdjustWindowRectExForDpi(&r, kStyle, FALSE, kExStyle, static_cast<UINT>(dpi_));
        return {r.right - r.left, r.bottom - r.top};
    }

    // Lays out every item for the current state, then sizes the window to fit, or to the screen with scrolling.
    void Arrange() {
        items_.clear();
        const float left = kMargin, right = width_ - kMargin, in = left + kPad, inRight = right - kPad;
        float y = 8;
        size_t card = 0;
        const auto open = [&](const wchar_t* title, const wchar_t* key = L"") {
            card = items_.size();
            items_.push_back({Kind::Card, {left, y, right, y}});
            y += 10;
            if (title) {
                items_.push_back({Kind::Heading, {in, y, inRight, y + 18}, PanelCmd::None, 0, title, key});
                y += 25;
            }
        };
        const auto close = [&](float bottom) {
            y += bottom;
            items_[card].r.bottom = y;
            y += kGap;
        };
        const auto choices = [&](const std::vector<PanelState::Choice>& list, int selected, PanelCmd cmd, int columns) {
            const float gap = 6, w = (inRight - in - gap * (columns - 1)) / columns;
            for (int i = 0; i < static_cast<int>(list.size()); ++i) {
                const float x = in + (i % columns) * (w + gap), top = y + (i / columns) * (kChip + gap);
                items_.push_back({Kind::Chip, {x, top, x + w, top + kChip}, cmd, i, list[i].name, list[i].key, i == selected});
            }
            y += (static_cast<int>(list.size()) + columns - 1) / columns * (kChip + gap) - gap;
        };
        const auto toggle = [&](const wchar_t* label, const wchar_t* key, PanelCmd cmd, bool on, bool enabled = true) {
            items_.push_back({Kind::Switch, {in, y, inRight, y + kRow}, cmd, 0, label, key, on, enabled});
            y += kRow;
        };
        const auto button = [&](const wchar_t* label, PanelCmd cmd, float x0, float x1, float h) {
            items_.push_back({Kind::Button, {x0, y, x1, y + h}, cmd, 0, label});
        };

        open(nullptr);
        items_.push_back({Kind::Status, {in, y, inRight, y + 28}, PanelCmd::None, 0, state_.status});
        y += 34;
        const float middle = (in + inRight) / 2;
        button(state_.pictureHidden ? L"Show picture" : L"Hide picture", PanelCmd::HidePicture, in, middle - 3, 28);
        button(state_.fullscreen ? L"Window" : L"Fullscreen", PanelCmd::Fullscreen, middle + 3, inRight, 28);
        y += 28;
        close(10);

        // Side by side on one line across the panel, the open one underlined.
        y -= 4;
        const float half = (left + right) / 2;
        items_.push_back({Kind::Tab, {left, y, half, y + kTab}, PanelCmd::Tab, 0, L"View", L"", tab_ == 0});
        items_.push_back({Kind::Tab, {half, y, right, y + kTab}, PanelCmd::Tab, 1, state_.updateWaiting ? L"App (update)" : L"App", L"", tab_ == 1});
        y += kTab + kGap;
        if (tab_ == 0) ArrangeView(open, close, choices, toggle, button, y, in, inRight);
        else {
            // What's about the player and the PC. Nothing here differs per game; everything on the other tab can.
            open(L"Main eye", L"E");
            choices({{L"Left", L""}, {L"Right", L""}}, state_.eye, PanelCmd::Eye, 2);
            close(12);
            open(L"Output size");
            choices(state_.outputSizes, state_.outputSize, PanelCmd::OutputSize, static_cast<int>(std::max<size_t>(1, state_.outputSizes.size())));
            close(12);
            open(L"Frame rate");
            choices(state_.frameRates, state_.frameRate, PanelCmd::FrameRate, static_cast<int>(std::max<size_t>(1, state_.frameRates.size())));
            close(12);
            open(L"While no game is running");
            choices({{L"Transparent", L""}, {L"Black", L""}, {L"Picture", L""}}, state_.idle, PanelCmd::Idle, 3);
            if (state_.idle == 2) {
                y += 8;
                button(L"Change", PanelCmd::IdlePicture, inRight - 84, inRight, 26);
                items_.push_back({Kind::Text, {in, y, inRight - 90, y + 26}, PanelCmd::None, 0, state_.idlePicture});
                y += 26;
                close(10);
            } else close(12);
            open(L"Capture");
            y -= 4;
            toggle(L"Capture any game through SteamVR", L"C", PanelCmd::Compositor, state_.compositor, true);
            toggle(L"Show overlays (SteamVR's mirror)", L"V", PanelCmd::ShowOverlays, state_.showOverlays, true);
            toggle(L"Use the mirror if nothing else works", L"M", PanelCmd::MirrorFallback, state_.mirrorFallback, true);
            toggle(L"Open with SteamVR", L"", PanelCmd::StartWithSteamVR, state_.startWithSteamVR, true);
            close(4);
            open(L"Updates");
            if (state_.canUpdate) {
                choices({{L"Automatic", L""}, {L"Tell me", L""}, {L"Off", L""}}, state_.updates, PanelCmd::Updates, 3);
                y += 8;
            }
            if (!state_.updateButton.empty()) button(state_.updateButton.c_str(), PanelCmd::UpdateNow, inRight - 84, inRight, 26);
            items_.push_back({Kind::Text, {in, y, state_.updateButton.empty() ? inRight : inRight - 90, y + 26}, PanelCmd::None, 0, state_.updateStatus});
            y += 26;
            close(10);
            items_.push_back({Kind::Text, {in, y - 4, inRight, y + 14}, PanelCmd::None, 0, L"These are the same for every game."});
            y += 20;
        }
        content_ = y;
        FitWindow();
    }

    // The settings that can differ per game. The arguments are Arrange's own building blocks and its position.
    template <class Open, class Close, class Choices, class Toggle, class Button>
    void ArrangeView(const Open& open, const Close& close, const Choices& choices, const Toggle& toggle, const Button& button, float& y, const float in, const float inRight) {
        if (!state_.game.empty()) {
            open(state_.game.c_str(), L"X");
            choices({{L"General settings", L""}, {L"This game's own", L""}}, state_.gameSettings, PanelCmd::GameSettings, 2);
            y += 8;
            float x = inRight;
            button(L"Paste", PanelCmd::PasteGame, x - 48, x, 26), x -= 54;
            if (state_.gameSettings) button(L"Copy", PanelCmd::CopyGame, x - 48, x, 26), x -= 54;
            if (state_.gameSettings && state_.canResetGame) button(L"Reset", PanelCmd::ResetGame, x - 48, x, 26), x -= 54;
            items_.push_back({Kind::Text, {in, y, x - 2, y + 26}, PanelCmd::None, 0,
                              state_.gameSettings ? state_.gameOrigin : L"Changes count for other games too"});
            y += 26;
            close(10);
        }

        open(L"Stabilization");
        choices(state_.presets, state_.preset, PanelCmd::Preset, 3);
        y += 8;
        float x = inRight;
        if (state_.canEditCopy) button(L"Edit a copy", PanelCmd::EditCopy, x - 82, x, 26), x -= 88;
        if (state_.canDelete) button(L"Delete", PanelCmd::DeletePreset, x - 56, x, 26), x -= 62;
        items_.push_back({Kind::Text, {in, y, x - 4, y + 26}, PanelCmd::None, 0, state_.presetHint});
        y += 26;
        if (state_.custom) {
            y += 6;
            if (!state_.startFrom.empty()) {  // copy a preset's values into the sliders, then adjust them
                items_.push_back({Kind::Text, {in, y, inRight, y + 18}, PanelCmd::None, 0, L"Start from a preset, then adjust"});
                y += 22;
                const int columns = 4;
                const float gap = 6, w = (inRight - in - gap * (columns - 1)) / columns;
                const int count = static_cast<int>(state_.startFrom.size());
                for (int k = 0; k < count; ++k) {
                    const int i = state_.startFrom[k];
                    const float x0 = in + (k % columns) * (w + gap), top = y + (k / columns) * (26 + gap);
                    items_.push_back({Kind::Button, {x0, top, x0 + w, top + 26}, PanelCmd::StartFrom, i, state_.presets[i].name});
                }
                y += (count + columns - 1) / columns * (26 + gap) - gap + 10;
            }
            for (int i = 0; i < static_cast<int>(state_.sliders.size()); ++i) {
                items_.push_back({Kind::Slider, {in, y, inRight, y + 46}, PanelCmd::Slider, i, state_.sliders[i].name});
                y += 50;
            }
            y += 4;
            items_.push_back({Kind::NameBox, {in, y, inRight - 84 - 96, y + 28}});
            button(L"Save preset", PanelCmd::SavePreset, inRight - 84 - 90, inRight - 84 - 6, 28);
            button(L"Defaults", PanelCmd::BackToDefaults, inRight - 78, inRight, 28);
            y += 28;
        }
        y += 4;
        toggle(L"Keep the horizon level", L"U", PanelCmd::Upright, state_.upright);
        close(4);

        open(L"Eyes");
        y -= 4;
        toggle(L"Other eye fills the side", L"D", PanelCmd::BothEyes, state_.bothEyes);
        toggle(L"Line up the eyes at the join", L"", PanelCmd::AlignSeam, state_.alignSeam, state_.bothEyes);
        toggle(L"Undo the game's edge darkening", L"", PanelCmd::UndoVignette, state_.undoVignette, state_.bothEyes);
        toggle(L"Match the blur at the join", L"", PanelCmd::MatchBlur, state_.matchBlur, state_.bothEyes);
        close(4);

        open(L"Picture");
        y -= 4;
        toggle(L"Symmetric view", L"S", PanelCmd::Symmetric, state_.symmetric);
        toggle(L"Blur-fill the black edges", L"B", PanelCmd::FillEdges, state_.fillEdges);
        toggle(L"Gamma fix (too dark or washed out)", L"G", PanelCmd::Gamma, state_.gamma);
        close(4);

    }

    // Sizes the window to what was laid out, or to the screen with scrolling.
    void FitWindow() {
        if (IsIconic(hwnd_)) return;  // once it's back
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        const int chrome = OuterSize(0, 0).cy;
        int room = mi.rcWork.bottom - mi.rcWork.top - chrome;
        wchar_t screenHeight[8] = {};  // tests: pretend the screen is this many pixels high
        if (GetEnvironmentVariableW(L"POX_VIEWER_TEST_SCREEN_HEIGHT", screenHeight, 8) > 0) room = std::min(room, _wtoi(screenHeight) - chrome);
        int height = std::min(Px(content_), room);
        if (wantedHeight_ > 0) height = std::min(height, Px(wantedHeight_));
        if (sizing_) {  // the player holds the edge: take the size as it is
            RECT client{};
            GetClientRect(hwnd_, &client);
            height = client.bottom;
        }
        view_ = height * 96 / dpi_;
        scroll_ = std::clamp(scroll_, 0.0f, std::max(0.0f, content_ - view_));
        if (sizing_) {
            PlaceNameBox();
            return;
        }
        const SIZE outer = OuterSize(Px(width_), height);
        RECT now{};
        GetWindowRect(hwnd_, &now);
        // Keep it on the screen when it grows.
        const LONG top = std::clamp(now.top, mi.rcWork.top, std::max(mi.rcWork.top, mi.rcWork.bottom - outer.cy));
        if (now.right - now.left != outer.cx || now.bottom - now.top != outer.cy || top != now.top) {
            fitting_ = true;
            SetWindowPos(hwnd_, nullptr, now.left, top, outer.cx, outer.cy, SWP_NOZORDER | SWP_NOACTIVATE);
            fitting_ = false;
        }
        PlaceNameBox();
    }

    // The player dragged an edge. Tall enough for everything means it fits itself again, on every tab.
    void TakeSize() {
        RECT client{};
        GetClientRect(hwnd_, &client);
        if (client.right <= 0 || client.bottom <= 0) return;
        width_ = std::clamp(client.right * 96 / dpi_, kMinWidth, kMaxWidth);
        HideTip();
        sizing_ = true;
        Arrange();
        sizing_ = false;
        // Unless this tab is the short one, and the height was chosen on the other.
        if (client.bottom < Px(content_)) wantedHeight_ = client.bottom * 96 / dpi_;
        else if (wantedHeight_ < content_) wantedHeight_ = 0;
        InvalidateRect(hwnd_, nullptr, FALSE);
        handler_(PanelCmd::Resized, static_cast<int>(std::lround(width_)), std::round(wantedHeight_));
    }

    void PlaceNameBox() {
        const Item* box = nullptr;
        for (const Item& i : items_)
            if (i.kind == Kind::NameBox) box = &i;
        if (!box) {
            if (GetFocus() == edit_) SetFocus(hwnd_);
            ShowWindow(edit_, SW_HIDE);
            return;
        }
        const int h = Px(17);
        const int top = Px((box->r.top + box->r.bottom) / 2 - scroll_) - h / 2;
        SetWindowPos(edit_, nullptr, Px(box->r.left + 8), top, Px(box->r.right - box->r.left - 16), h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    void MakeEditFont() {
        if (editFont_) DeleteObject(editFont_);
        editFont_ = CreateFontW(-Px(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
    }

    static bool Clickable(const Item& i) { return i.cmd != PanelCmd::None && i.enabled; }
    const Item* Find(Id id) const {
        for (const Item& i : items_)
            if (i.cmd != PanelCmd::None && Id(i.cmd, i.index) == id) return &i;
        return nullptr;
    }
    Id HitTest(int px, int py) const {
        const float x = px * 96 / dpi_, y = py * 96 / dpi_ + scroll_;
        for (const Item& i : items_)
            if (Clickable(i) && x >= i.r.left && x < i.r.right && y >= i.r.top && y < i.r.bottom) return {i.cmd, i.index};
        return {PanelCmd::None, 0};
    }
    void Activate(const Item& i) {
        // Copied first: the handler changes the state, and with it the items.
        const PanelCmd cmd = i.cmd;
        const int index = i.kind == Kind::Switch ? !i.on : i.index;
        if (cmd == PanelCmd::Tab) {
            ShowTab(index);
            return;
        }
        if (i.kind != Kind::Slider) handler_(cmd, index, 0);
    }
    void ShowTab(int tab) {
        if (tab == tab_) return;
        tab_ = tab;
        scroll_ = 0;
        Arrange();
        for (const Item& i : items_)
            if (i.kind == Kind::Switch) slide_[i.cmd] = i.on ? 1.0f : 0.0f;  // may have changed while out of sight
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    void DragSlider(int px) {
        const Item* i = Find(pressed_);
        if (!i) return;
        const float x = px * 96 / dpi_, inset = 8;
        handler_(PanelCmd::Slider, i->index, std::clamp((x - i->r.left - inset) / (i->r.right - i->r.left - 2 * inset), 0.0f, 1.0f));
    }
    void ScrollTo(float to) {
        HideTip();
        to = std::clamp(to, 0.0f, std::max(0.0f, content_ - view_));
        if (to == scroll_) return;
        scroll_ = to;
        PlaceNameBox();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    // Its handle, in the margin beside the cards. Empty if everything fits.
    D2D1_RECT_F ScrollBar() const {
        if (content_ <= view_ + 1) return {};
        const float h = std::max(24.0f, view_ * view_ / content_), top = (view_ - h) * scroll_ / (content_ - view_);
        return {width_ - 8, top + 3, width_ - 3, top + h - 3};
    }
    bool OnScrollBar(int px) const { return content_ > view_ + 1 && px * 96 / dpi_ >= width_ - 11; }
    void DragBar(int py) {
        const D2D1_RECT_F bar = ScrollBar();
        const float h = bar.bottom - bar.top + 6, room = view_ - h;
        if (room > 1) ScrollTo((py * 96 / dpi_ - barGrip_) / room * (content_ - view_));
    }
    void MoveFocus(int step) {
        std::vector<const Item*> stops;
        for (const Item& i : items_)
            if (Clickable(i)) stops.push_back(&i);
        if (stops.empty()) return;
        int at = step > 0 ? -1 : static_cast<int>(stops.size());
        for (int i = 0; i < static_cast<int>(stops.size()); ++i)
            if (Id(stops[i]->cmd, stops[i]->index) == focus_) at = i;
        at = (at + step + static_cast<int>(stops.size())) % static_cast<int>(stops.size());
        focus_ = {stops[at]->cmd, stops[at]->index};
        keyboard_ = true;
        if (stops[at]->r.top - 12 < scroll_) ScrollTo(stops[at]->r.top - 12);
        if (stops[at]->r.bottom + 12 > scroll_ + view_) ScrollTo(stops[at]->r.bottom + 12 - view_);
        WaitForTip(focus_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // ---- Tips ----

    // Switched-off settings have one too: that's when it's asked what they do.
    Id TipAt(int px, int py) const {
        const float x = px * 96 / dpi_, y = py * 96 / dpi_ + scroll_;
        for (const Item& i : items_)
            if (i.cmd != PanelCmd::None && x >= i.r.left && x < i.r.right && y >= i.r.top && y < i.r.bottom) return {i.cmd, i.index};
        return {PanelCmd::None, 0};
    }
    void WaitForTip(Id id) {
        if (id == tip_) return;
        HideTip();
        tip_ = id;
        if (id.first != PanelCmd::None && !TipFor(id).what.empty()) SetTimer(hwnd_, kTipTimer, kTipDelayMs, nullptr);
    }
    // Until the mouse or the focus goes to something else.
    void HideTip() {
        KillTimer(hwnd_, kTipTimer);
        if (tipShown_) InvalidateRect(hwnd_, nullptr, FALSE);
        tipShown_ = false;
    }
    void DrawTip() {
        const Item* item = tipShown_ ? Find(tip_) : nullptr;
        if (!item) return;
        const Tip tip = TipFor(tip_);
        const float left = kMargin, right = width_ - kMargin, pad = 10, gap = 5;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> what, suggestion;
        DWRITE_TEXT_METRICS size{}, more{};
        const std::wstring suggested = tip.suggestion.empty() ? L"" : L"Suggestion: " + tip.suggestion;
        if (FAILED(dwrite_->CreateTextLayout(tip.what.c_str(), static_cast<UINT32>(tip.what.size()), tipFont_.Get(), right - left - 2 * pad, 1000, &what)) ||
            FAILED(dwrite_->CreateTextLayout(suggested.c_str(), static_cast<UINT32>(suggested.size()), tipFont_.Get(), right - left - 2 * pad, 1000, &suggestion)))
            return;
        what->GetMetrics(&size);
        if (!suggested.empty()) suggestion->GetMetrics(&more), more.height += gap;
        const float height = size.height + more.height + 2 * pad;
        // Below the setting, or above it if there's no room or the name box is there: that's a window, and would cover it.
        float top = item->r.bottom - scroll_ + 6;
        bool above = top + height > view_ - 4;
        for (const Item& i : items_)
            if (i.kind == Kind::NameBox && i.r.top - scroll_ < top + height && i.r.bottom - scroll_ > top) above = true;
        if (above) top = std::max(4.0f, item->r.top - scroll_ - 6 - height);
        const D2D1_RECT_F r{left, top, right, top + height};
        Fill({r.left - 1, r.top - 1, r.right + 1, r.bottom + 1}, 9, 0x555E70);
        Fill(r, 8, 0x2C313C);
        brush_->SetColor(Mix(kText, kText, 0));
        target_->DrawTextLayout({left + pad, top + pad}, what.Get(), brush_.Get());
        brush_->SetColor(Mix(kAccent, kAccent, 0));
        if (!suggested.empty()) target_->DrawTextLayout({left + pad, top + pad + size.height + gap}, suggestion.Get(), brush_.Get());
    }

    // ---- Drawing ----

    void ReleaseBitmap() {
        if (memory_) DeleteDC(memory_);
        if (bitmap_) DeleteObject(bitmap_);
        memory_ = nullptr;
        bitmap_ = nullptr;
    }
    void Paint() {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd_, &ps);
        RECT client{};
        GetClientRect(hwnd_, &client);
        if (client.right > 0 && client.bottom > 0) {
            if (!bitmap_ || bitmapSize_.cx != client.right || bitmapSize_.cy != client.bottom) {
                ReleaseBitmap();
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                bi.bmiHeader.biWidth = client.right;
                bi.bmiHeader.biHeight = -client.bottom;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                memory_ = CreateCompatibleDC(dc);
                bitmap_ = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                SelectObject(memory_, bitmap_);
                bitmapSize_ = {client.right, client.bottom};
            }
            if (!target_) {
                const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                if (SUCCEEDED(d2d_->CreateDCRenderTarget(&props, &target_))) target_->CreateSolidColorBrush(D2D1::ColorF(0), brush_.ReleaseAndGetAddressOf());
            }
            if (target_ && brush_ && SUCCEEDED(target_->BindDC(memory_, &client))) {
                target_->SetDpi(dpi_, dpi_);
                target_->BeginDraw();
                Draw();
                if (target_->EndDraw() == D2DERR_RECREATE_TARGET) target_.Reset();
            }
            BitBlt(dc, 0, 0, client.right, client.bottom, memory_, 0, 0, SRCCOPY);
        }
        EndPaint(hwnd_, &ps);
    }

    void Fill(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
        brush_->SetColor(c);
        target_->FillRoundedRectangle({r, radius, radius}, brush_.Get());
    }
    void Fill(const D2D1_RECT_F& r, float radius, UINT32 rgb) { Fill(r, radius, Mix(rgb, rgb, 0)); }
    void Text(const std::wstring& s, IDWriteTextFormat* format, const D2D1_RECT_F& r, UINT32 rgb, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (r.right <= r.left) return;
        format->SetTextAlignment(align);
        brush_->SetColor(Mix(rgb, rgb, 0));
        target_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), format, r, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    void Circle(float x, float y, float radius, const D2D1_COLOR_F& c) {
        brush_->SetColor(c);
        target_->FillEllipse({{x, y}, radius, radius}, brush_.Get());
    }

    void KeyCap(const std::wstring& key, const D2D1_RECT_F& r) {
        Fill(r, 4, kControl);
        Text(key, keycap_.Get(), r, kMuted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void Draw() {
        target_->Clear(Mix(kBack, kBack, 0));
        target_->SetTransform(D2D1::Matrix3x2F::Translation(0, -std::round(scroll_ * dpi_ / 96) * 96 / dpi_));
        for (const Item& i : items_) {
            const bool hover = Id(i.cmd, i.index) == hover_ && Clickable(i);
            const bool down = hover && pressed_ == hover_;
            const float mid = (i.r.top + i.r.bottom) / 2;
            switch (i.kind) {
                case Kind::Card: Fill(i.r, 10, kCard); break;
                case Kind::Heading:
                    Text(i.label, heading_.Get(), i.r, kMuted);
                    if (!i.key.empty()) KeyCap(i.key, {i.r.right - 18, i.r.top, i.r.right, i.r.bottom});
                    break;
                case Kind::Text: Text(i.label, small_.Get(), i.r, kMuted); break;
                case Kind::Status: {
                    const UINT32 colour = state_.light == PanelState::Light::Live ? kAccent : state_.light == PanelState::Light::Message ? kText : kAmber;
                    Circle(i.r.left + 6, mid, 8, [&] { auto c = Mix(kCard, colour, 0.28f); return c; }());
                    Circle(i.r.left + 6, mid, 4, Mix(colour, colour, 0));
                    Text(i.label, state_.light == PanelState::Light::Message ? body_.Get() : strong_.Get(), {i.r.left + 22, i.r.top, i.r.right, i.r.bottom}, kText);
                    break;
                }
                case Kind::Tab:
                    if (hover) Fill({i.r.left, i.r.top, i.r.right, i.r.bottom - 1}, 6, Mix(kBack, kHover, down ? 0.75f : 0.5f));
                    Fill({i.r.left, i.r.bottom - 1, i.r.right, i.r.bottom}, 0, 0x343A47);
                    if (i.on) Fill({i.r.left, i.r.bottom - 3, i.r.right, i.r.bottom}, 1.5f, kAccent);
                    Text(i.label, i.on ? strong_.Get() : body_.Get(), {i.r.left + 6, i.r.top, i.r.right - 6, i.r.bottom - 2}, i.on ? kText : kMuted, DWRITE_TEXT_ALIGNMENT_CENTER);
                    break;
                case Kind::Chip: {
                    Fill(i.r, 7, i.on ? Mix(kAccent, 0xFFFFFF, hover ? 0.15f : 0) : Mix(down ? kAccent : hover ? kHover : kControl, kControl, down ? 0.75f : 0));
                    // With a key, the name is centred in what's left of it.
                    D2D1_RECT_F r{i.r.left + 6, i.r.top, i.r.right - 6, i.r.bottom};
                    if (!i.key.empty()) {
                        Text(i.key, keycap_.Get(), {i.r.right - 18, i.r.top, i.r.right - 8, i.r.bottom}, i.on ? 0x2B6B4B : kFaint, DWRITE_TEXT_ALIGNMENT_TRAILING);
                        r.right -= 10;
                        r.left += 4;
                    }
                    Text(i.label, i.on ? strong_.Get() : body_.Get(), r, i.on ? kOnAccent : kText, DWRITE_TEXT_ALIGNMENT_CENTER);
                    break;
                }
                case Kind::Switch: {
                    const float t = slide_[i.cmd], dim = i.enabled ? 0.0f : 0.6f;
                    const D2D1_RECT_F track{i.r.right - 36, mid - 10, i.r.right, mid + 10};
                    D2D1_COLOR_F on = Mix(hover ? 0x3D4453 : 0x353B48, kAccent, t);
                    const D2D1_COLOR_F card = Mix(kCard, kCard, 0);
                    const auto faded = [&](D2D1_COLOR_F c) { return D2D1_COLOR_F{c.r + (card.r - c.r) * dim, c.g + (card.g - c.g) * dim, c.b + (card.b - c.b) * dim, 1}; };
                    Fill(track, 10, faded(on));
                    Circle(track.left + 10 + 16 * t, mid, down ? 6.2f : 7, faded(Mix(0xC5CAD4, kOnAccent, t)));
                    if (!i.key.empty()) KeyCap(i.key, {track.left - 30, mid - 9, track.left - 12, mid + 9});
                    Text(i.label, body_.Get(), {i.r.left, i.r.top, track.left - (i.key.empty() ? 8.0f : 36.0f), i.r.bottom}, !i.enabled ? kFaint : kText);
                    break;
                }
                case Kind::Button: {
                    Fill(i.r, 7, down ? kControl : hover ? kHover : kControl);
                    Text(i.label, small_.Get(), {i.r.left + 4, i.r.top, i.r.right - 4, i.r.bottom}, i.cmd == PanelCmd::DeletePreset ? kDanger : kText, DWRITE_TEXT_ALIGNMENT_CENTER);
                    break;
                }
                case Kind::Slider: {
                    if (i.index >= static_cast<int>(state_.sliders.size())) break;
                    const PanelState::SliderState& s = state_.sliders[i.index];
                    const bool active = hover || pressed_ == Id(i.cmd, i.index);
                    const D2D1_RECT_F line{i.r.left, i.r.top, i.r.right, i.r.top + 22};
                    Text(s.name, body_.Get(), {line.left, line.top, line.right - 60, line.bottom}, kText);
                    Text(s.value, strong_.Get(), {line.right - 60, line.top, line.right, line.bottom}, kText, DWRITE_TEXT_ALIGNMENT_TRAILING);
                    const float ty = i.r.top + 33, x0 = i.r.left + 8, x1 = i.r.right - 8, at = x0 + (x1 - x0) * s.position;
                    Fill({i.r.left, ty - 2, i.r.right, ty + 2}, 2, 0x353B48);
                    Fill({i.r.left, ty - 2, at, ty + 2}, 2, kAccent);
                    if (active) Circle(at, ty, 11, Mix(kCard, kAccent, 0.25f));
                    Circle(at, ty, 7, Mix(kAccent, 0xFFFFFF, active ? 0.2f : 0));
                    break;
                }
                case Kind::NameBox: Fill(i.r, 7, kControl); break;
            }
            if (keyboard_ && Clickable(i) && Id(i.cmd, i.index) == focus_ && GetFocus() == hwnd_) {
                brush_->SetColor(Mix(kText, kText, 0));
                target_->DrawRoundedRectangle({{i.r.left - 3, i.r.top - 1.5f, i.r.right + 3, i.r.bottom + 1.5f}, 8, 8}, brush_.Get(), 1.5f);
            }
        }
        target_->SetTransform(D2D1::Matrix3x2F::Identity());
        if (const D2D1_RECT_F bar = ScrollBar(); bar.bottom > bar.top) Fill(bar, 2.5f, draggingBar_ || overBar_ ? 0x7D879A : 0x4A5160);
        DrawTip();
    }

    void StepSlides() {
        bool moving = false;
        for (const Item& i : items_) {
            if (i.kind != Kind::Switch) continue;
            float& t = slide_[i.cmd];
            const float to = i.on ? 1.0f : 0.0f;
            t += (to - t) * 0.35f;
            if (std::fabs(to - t) < 0.02f) t = to;
            else moving = true;
        }
        if (!moving) KillTimer(hwnd_, kSlideTimer);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: Paint(); return 0;
            case WM_TIMER:
                if (wp == kSlideTimer) StepSlides();
                if (wp == kTipTimer) {
                    KillTimer(hwnd_, kTipTimer);
                    tipShown_ = true;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            case WM_MOUSEMOVE: {
                if (draggingBar_) {
                    DragBar(GET_Y_LPARAM(lp));
                    return 0;
                }
                if (OnScrollBar(GET_X_LPARAM(lp)) != overBar_) {
                    overBar_ = !overBar_;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                if (pressed_.first == PanelCmd::Slider) {
                    DragSlider(GET_X_LPARAM(lp));
                    return 0;
                }
                const Id over = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)), about = TipAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (over != hover_ || about != tip_) {
                    hover_ = over;
                    WaitForTip(about);
                    TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd_, 0};
                    TrackMouseEvent(&t);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                hover_ = {PanelCmd::None, 0};
                overBar_ = false;
                WaitForTip(hover_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            case WM_SETCURSOR:
                if (reinterpret_cast<HWND>(wp) == hwnd_ && LOWORD(lp) == HTCLIENT) {
                    SetCursor(LoadCursorW(nullptr, hover_.first != PanelCmd::None ? IDC_HAND : IDC_ARROW));
                    return TRUE;
                }
                break;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
                SetFocus(hwnd_);
                keyboard_ = false;
                HideTip();
                if (OnScrollBar(GET_X_LPARAM(lp))) {
                    // Beside the handle: it jumps there first, held in the middle.
                    const D2D1_RECT_F bar = ScrollBar();
                    const float y = GET_Y_LPARAM(lp) * 96 / dpi_;
                    const bool on = y >= bar.top - 3 && y < bar.bottom + 3;
                    barGrip_ = on ? y - (bar.top - 3) : (bar.bottom - bar.top + 6) / 2;
                    draggingBar_ = true;
                    SetCapture(hwnd_);
                    DragBar(GET_Y_LPARAM(lp));
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                hover_ = pressed_ = focus_ = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (pressed_.first != PanelCmd::None) SetCapture(hwnd_);
                if (pressed_.first == PanelCmd::Slider) DragSlider(GET_X_LPARAM(lp));
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            case WM_LBUTTONUP: {
                if (draggingBar_) {
                    ReleaseCapture();  // WM_CAPTURECHANGED does the rest
                    return 0;
                }
                const Id was = pressed_;
                pressed_ = {PanelCmd::None, 0};
                if (GetCapture() == hwnd_) ReleaseCapture();
                InvalidateRect(hwnd_, nullptr, FALSE);
                if (was.first != PanelCmd::None && was == HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)))
                    if (const Item* i = Find(was)) Activate(*i);
                return 0;
            }
            case WM_CAPTURECHANGED:
                pressed_ = {PanelCmd::None, 0};
                if (draggingBar_) InvalidateRect(hwnd_, nullptr, FALSE);
                draggingBar_ = false;
                return 0;
            case WM_MOUSEWHEEL: ScrollTo(scroll_ - GET_WHEEL_DELTA_WPARAM(wp) * 0.5f); return 0;
            case WM_KEYDOWN: {
                const Item* i = Find(focus_);
                HideTip();
                if (wp == VK_TAB) MoveFocus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
                else if ((wp == VK_SPACE || wp == VK_RETURN) && i && Clickable(*i)) keyboard_ = true, Activate(*i);
                else if ((wp == VK_LEFT || wp == VK_RIGHT) && i && i->kind == Kind::Slider && i->index < static_cast<int>(state_.sliders.size()))
                    handler_(PanelCmd::Slider, i->index, std::clamp(state_.sliders[i->index].position + (wp == VK_LEFT ? -0.01f : 0.01f), 0.0f, 1.0f));
                else if (wp == VK_NEXT || wp == VK_PRIOR) ScrollTo(scroll_ + (wp == VK_PRIOR ? -0.9f : 0.9f) * view_);
                else if (wp == VK_DOWN || wp == VK_UP) ScrollTo(scroll_ + (wp == VK_UP ? -40.0f : 40.0f));
                return 0;
            }
            case WM_SETFOCUS:
            case WM_KILLFOCUS:
                HideTip();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            case WM_CTLCOLOREDIT:
                SetTextColor(reinterpret_cast<HDC>(wp), ToColorref(kText));
                SetBkColor(reinterpret_cast<HDC>(wp), ToColorref(kControl));
                return reinterpret_cast<LRESULT>(editBrush_);
            case WM_DPICHANGED: {
                dpi_ = static_cast<float>(HIWORD(wp));
                const RECT* r = reinterpret_cast<const RECT*>(lp);
                fitting_ = true;
                SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
                fitting_ = false;
                MakeEditFont();
                if (shown_) Arrange();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            case WM_GETMINMAXINFO: {
                if (!shown_) break;
                const SIZE least = OuterSize(Px(kMinWidth), Px(std::min(kMinHeight, content_))), most = OuterSize(Px(kMaxWidth), Px(content_));
                auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
                limits->ptMinTrackSize = {least.cx, least.cy};
                limits->ptMaxTrackSize = {most.cx, most.cy};
                return 0;
            }
            case WM_SIZE:
                if (wp == SIZE_MINIMIZED) {
                    minimized_ = true;
                    return 0;
                }
                // Windows sends this when the window is first shown too, with nothing changed.
                if (shown_ && !fitting_ && !minimized_ && wp == SIZE_RESTORED && lp != size_) TakeSize();
                size_ = lp;
                if (minimized_) {  // what's in it may have changed meanwhile
                    minimized_ = false;
                    Arrange();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            case WM_SYSCOMMAND:
                if ((wp & 0xFFF0) == SC_MINIMIZE && GetForegroundWindow() == hwnd_) handler_(PanelCmd::Leaving, 0, 0);
                break;
            case WM_CLOSE:
                Show(false);
                handler_(PanelCmd::Closed, 0, 0);
                return 0;
            case kTestFindItem:
                if (const Item* i = Find({static_cast<PanelCmd>(wp & 255), static_cast<int>(wp >> 8)}))
                    return MAKELRESULT(Px((i->r.left + i->r.right) / 2), Px((i->r.top + i->r.bottom) / 2 - scroll_));
                return -1;
            case kTestShowTip: {
                if (wp == 0) return tipShown_;
                const Id id{static_cast<PanelCmd>(wp & 255), static_cast<int>(wp >> 8)};
                const Tip tip = TipFor(id);
                if (!Find(id) || tip.what.empty()) return 0;
                HideTip();
                tip_ = id;
                tipShown_ = true;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return tip.suggestion.empty() ? 1 : 2;
            }
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }
    // The name box, with "Preset name" in it while it's empty.
    static LRESULT CALLBACK EditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<ControlPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        const LRESULT result = CallWindowProcW(self->editProc_, hwnd, msg, wp, lp);
        if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_SETTEXT) InvalidateRect(hwnd, nullptr, TRUE);
        if (msg == WM_PAINT && GetWindowTextLengthW(hwnd) == 0 && GetFocus() != hwnd) {
            HDC dc = GetDC(hwnd);
            const HGDIOBJ font = SelectObject(dc, self->editFont_);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, ToColorref(kMuted));
            RECT r{};
            GetClientRect(hwnd, &r);
            DrawTextW(dc, L"Preset name", -1, &r, DT_SINGLELINE | DT_LEFT | DT_TOP);
            SelectObject(dc, font);
            ReleaseDC(hwnd, dc);
        }
        return result;
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* self = static_cast<ControlPanel*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        auto* self = reinterpret_cast<ControlPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        return self ? self->Handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    Handler handler_;
    HWND hwnd_ = nullptr, edit_ = nullptr, owner_ = nullptr;
    HFONT editFont_ = nullptr;
    WNDPROC editProc_ = nullptr;
    HBRUSH editBrush_ = nullptr;
    float dpi_ = 96;
    PanelState state_;
    bool shown_ = false;
    std::vector<Item> items_;
    float content_ = 0, view_ = 0, scroll_ = 0;  // the whole panel's height, the visible part's, and where that starts
    std::map<PanelCmd, float> slide_;            // each switch's knob, 0 off to 1 on
    Id hover_{PanelCmd::None, 0}, pressed_{PanelCmd::None, 0}, focus_{PanelCmd::None, 0};
    float width_ = kMinWidth, wantedHeight_ = 0;  // as the player sized it; no wanted height: fit what's in it
    bool fitting_ = false, sizing_ = false;       // sizing the window ourselves, or the player is
    bool minimized_ = false;
    LPARAM size_ = 0;                             // the last WM_SIZE's
    bool draggingBar_ = false, overBar_ = false;
    float barGrip_ = 0;  // where on the scroll bar's handle it's held
    int tab_ = 0;  // 0: view, 1: app
    Id tip_{PanelCmd::None, 0};  // what a tip is shown for, or waited for
    bool tipShown_ = false;
    bool keyboard_ = false;  // show the focus ring only once the keyboard is used
    HDC memory_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    SIZE bitmapSize_{};
    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> body_, strong_, small_, heading_, keycap_, tipFont_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
};

}  // namespace pox
