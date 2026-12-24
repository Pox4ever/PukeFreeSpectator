// "Press T for settings", in the corner of the picture while the controls aren't on the screen. A click on it opens them too:
// the key only works while the viewer has the keyboard.
//
// OBS doesn't get it. It's a window of its own above the viewer's, and Window and Game Capture take only the viewer's.
// Display Capture, screenshots and the like leave it out because it asks Windows for that (WDA_EXCLUDEFROMCAPTURE; Windows 10
// from version 2004).
#pragma once

#include "panel.h"

namespace pox {

class SettingsHint {
public:
    ~SettingsHint() { ReleaseBitmap(); }

    bool Create(HINSTANCE instance, HWND viewer, std::function<void()> clicked) {
        viewer_ = viewer;
        clicked_ = std::move(clicked);
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf())) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()))) ||
            FAILED(dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"en-us", &text_)))
            return false;
        text_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        text_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        text_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        WNDCLASSW wc{};
        wc.lpfnWndProc = &SettingsHint::Proc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = L"PoxVrHint";
        RegisterClassW(&wc);
        const RealPixels real;
        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, viewer, nullptr, instance, this);
        // Tests take a picture of it, which this would leave black.
        if (hwnd_ && !GetEnvironmentVariableW(L"POX_VIEWER_TEST_SEE_HINT", nullptr, 0)) SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);
        return hwnd_ != nullptr;
    }

    bool Is(HWND h) const { return hwnd_ && h == hwnd_; }

    void Show(bool on) {
        if (!hwnd_ || on == shown_) return;
        shown_ = on;
        if (on) Follow();
        else ShowWindow(hwnd_, SW_HIDE);
    }

    // To the lower left corner of the picture, wherever that is now. Not if the picture is hardly bigger than this.
    void Follow() {
        if (!shown_) return;
        const RealPixels real;
        RECT client{};
        POINT corner{};
        GetClientRect(viewer_, &client);
        corner.y = client.bottom;
        ClientToScreen(viewer_, &corner);
        SetWindowPos(hwnd_, nullptr, corner.x, corner.y - 1, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);  // onto that monitor, for its scaling
        if (const UINT dpi = GetDpiForWindow(hwnd_); dpi != dpi_) {
            dpi_ = dpi;
            if (!Draw()) return;
        }
        const int margin = Px(kMargin);
        if (size_.cx + 2 * margin > client.right || size_.cy + 2 * margin > client.bottom) {
            ShowWindow(hwnd_, SW_HIDE);
            return;
        }
        SetWindowPos(hwnd_, nullptr, corner.x + margin, corner.y - margin - size_.cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

private:
    static constexpr float kMargin = 14, kHeight = 34, kPad = 13, kGap = 7, kKey = 21;

    int Px(float units) const { return static_cast<int>(std::lround(units * dpi_ / 96)); }

    float Width(const wchar_t* text) const {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(dwrite_->CreateTextLayout(text, static_cast<UINT32>(wcslen(text)), text_.Get(), 1000, kHeight, &layout))) layout->GetMetrics(&m);
        return std::ceil(m.width);
    }

    // Drawn once for each scaling, in software like the controls. Windows blends it with what's below.
    bool Draw() {
        const float before = Width(L"Press"), after = Width(L"for settings"), width = kPad + before + kGap + kKey + kGap + after + kPad;
        size_ = {Px(width), Px(kHeight)};
        ReleaseBitmap();
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = size_.cx;
        bi.bmiHeader.biHeight = -size_.cy;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        memory_ = CreateCompatibleDC(nullptr);
        bitmap_ = CreateDIBSection(memory_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap_) return false;
        old_ = SelectObject(memory_, bitmap_);
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        const RECT all{0, 0, size_.cx, size_.cy};
        if (FAILED(d2d_->CreateDCRenderTarget(&props, &target)) || FAILED(target->BindDC(memory_, &all)) || FAILED(target->CreateSolidColorBrush(D2D1::ColorF(0), &brush))) return false;
        target->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // the other kind needs to know what's below
        target->BeginDraw();
        target->Clear(D2D1::ColorF(0, 0.0f));
        const auto text = [&](const wchar_t* s, float x, float w) {
            brush->SetColor(D2D1::ColorF(0xE9EBEF));
            target->DrawTextW(s, static_cast<UINT32>(wcslen(s)), text_.Get(), {x, 0, x + w, kHeight - 1}, brush.Get());
        };
        // The colours are the controls' own. The edge keeps it visible on black.
        const D2D1_ROUNDED_RECT back{{0.5f, 0.5f, width - 0.5f, kHeight - 0.5f}, 9, 9};
        brush->SetColor(D2D1::ColorF(0x121418, 0.86f));
        target->FillRoundedRectangle(back, brush.Get());
        brush->SetColor(D2D1::ColorF(0x4A5160, 0.9f));
        target->DrawRoundedRectangle(back, brush.Get());
        const float key = kPad + before + kGap, top = (kHeight - kKey) / 2;
        brush->SetColor(D2D1::ColorF(0x3A404D));
        target->FillRoundedRectangle({{key, top, key + kKey, top + kKey}, 5, 5}, brush.Get());
        text(L"Press", kPad, before);
        text(L"T", key, kKey);
        text(L"for settings", key + kKey + kGap, after);
        if (FAILED(target->EndDraw())) return false;
        SIZE size = size_;
        POINT from{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        return UpdateLayeredWindow(hwnd_, nullptr, nullptr, &size, memory_, &from, 0, &blend, ULW_ALPHA) != FALSE;
    }

    void ReleaseBitmap() {
        if (old_) SelectObject(memory_, old_);
        if (bitmap_) DeleteObject(bitmap_);
        if (memory_) DeleteDC(memory_);
        old_ = nullptr;
        bitmap_ = nullptr;
        memory_ = nullptr;
    }

    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<SettingsHint*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (msg == WM_LBUTTONUP && self) {
            self->clicked_();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND viewer_ = nullptr, hwnd_ = nullptr;
    std::function<void()> clicked_;
    bool shown_ = false;
    UINT dpi_ = 0;  // it's drawn for this one
    SIZE size_{};
    HDC memory_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ old_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_;
};

}  // namespace pox
