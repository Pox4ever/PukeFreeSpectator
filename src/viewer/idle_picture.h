// The player's own picture, for while no game is running: an image, or a GIF that plays.
//
// Windows' own decoders read it (PNG, JPEG, GIF, BMP, TIFF, and WebP where Windows has that one). A GIF's frames are only the
// parts that change, so they're put together here, one at a time as they're needed: a long GIF takes no more memory than
// a short one.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <propvarutil.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace pox {

// The picture itself, as red, green, blue and alpha bytes with the alpha multiplied in. The thread that uses it must have COM.
class PictureFile {
public:
    static constexpr UINT kMostPixels = 4096;  // a side; larger images are scaled down

    bool Open(const std::wstring& path) {
        Close();
        if (!ReadFile(path) || !OpenDecoder()) {
            Close();
            return false;
        }
        if (!Moves()) {  // nothing more to read
            decoder_.Reset();
            stream_.Reset();
            file_ = {};
        }
        return true;
    }
    void Close() {
        decoder_.Reset();
        stream_.Reset();
        factory_.Reset();
        file_ = {};
        pixels_ = {};
        before_ = {};
        width_ = height_ = frames_ = frame_ = 0;
    }

    UINT width() const { return width_; }
    UINT height() const { return height_; }
    const std::vector<uint8_t>& pixels() const { return pixels_; }
    bool Moves() const { return frames_ > 1; }
    int DelayMs() const { return delayMs_; }  // how long the frame that's there now is to be seen

    // Goes on to the next frame, and from the last one to the first. False if nothing could be read.
    bool Next() {
        if (!Moves()) return false;
        if (frame_ + 1 < frames_ && Compose(frame_ + 1)) return true;
        frames_ = frame_ + 1;  // the end, or where a damaged file stops
        return frames_ > 1 && Compose(0);
    }

private:
    template <class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    // Read whole, so that the file isn't kept open: the player can replace or delete it.
    bool ReadFile(const std::wstring& path) {
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        DWORD got = 0;
        bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= 256 << 20;
        if (ok) {
            file_.resize(static_cast<size_t>(size.QuadPart));
            ok = ::ReadFile(f, file_.data(), static_cast<DWORD>(file_.size()), &got, nullptr) && got == file_.size();
        }
        CloseHandle(f);
        return ok;
    }

    bool OpenDecoder() {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory_))) || FAILED(factory_->CreateStream(&stream_)) ||
            FAILED(stream_->InitializeFromMemory(file_.data(), static_cast<DWORD>(file_.size()))) ||
            FAILED(factory_->CreateDecoderFromStream(stream_.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder_)))
            return false;
        GUID format{};
        UINT count = 0;
        if (FAILED(decoder_->GetContainerFormat(&format)) || FAILED(decoder_->GetFrameCount(&count)) || !count) return false;
        if (format != GUID_ContainerFormatGif) return OpenStill();
        ComPtr<IWICMetadataQueryReader> about;
        if (FAILED(decoder_->GetMetadataQueryReader(&about))) return false;
        width_ = Number(about.Get(), L"/logscrdesc/Width");
        height_ = Number(about.Get(), L"/logscrdesc/Height");
        if (!width_ || !height_ || width_ > kMostPixels || height_ > kMostPixels) return false;
        pixels_.resize(size_t{4} * width_ * height_);
        frames_ = count;
        return Compose(0);
    }

    bool OpenStill() {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converted, last;
        ComPtr<IWICBitmapSource> source;
        // Blue first until the end: the scaler gives that whatever it's given.
        if (FAILED(decoder_->GetFrame(0, &frame)) || FAILED(factory_->CreateFormatConverter(&converted)) || FAILED(factory_->CreateFormatConverter(&last)) ||
            FAILED(converted->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            return false;
        source = converted;
        UINT w = 0, h = 0;
        if (FAILED(source->GetSize(&w, &h)) || !w || !h) return false;
        if (std::max(w, h) > kMostPixels) {
            const double scale = static_cast<double>(kMostPixels) / std::max(w, h);
            ComPtr<IWICBitmapScaler> scaler;
            if (FAILED(factory_->CreateBitmapScaler(&scaler)) ||
                FAILED(scaler->Initialize(source.Get(), std::max(1u, static_cast<UINT>(std::lround(w * scale))), std::max(1u, static_cast<UINT>(std::lround(h * scale))), WICBitmapInterpolationModeFant)))
                return false;
            source = scaler;
        }
        // Phones store a photo as the sensor saw it, and say how it was held.
        ComPtr<IWICMetadataQueryReader> about;
        WICBitmapTransformOptions turn = WICBitmapTransformRotate0;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&about))) {
            switch (Number(about.Get(), L"System.Photo.Orientation")) {
                case 2: turn = WICBitmapTransformFlipHorizontal; break;
                case 3: turn = WICBitmapTransformRotate180; break;
                case 4: turn = WICBitmapTransformFlipVertical; break;
                case 6: turn = WICBitmapTransformRotate90; break;
                case 8: turn = WICBitmapTransformRotate270; break;
            }
        }
        if (turn != WICBitmapTransformRotate0) {
            ComPtr<IWICBitmap> held;
            ComPtr<IWICBitmapFlipRotator> turned;
            if (FAILED(factory_->CreateBitmapFromSource(source.Get(), WICBitmapCacheOnLoad, &held)) || FAILED(factory_->CreateBitmapFlipRotator(&turned)) ||
                FAILED(turned->Initialize(held.Get(), turn)))
                return false;
            source = turned;
        }
        if (FAILED(last->Initialize(source.Get(), GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(last->GetSize(&width_, &height_)))
            return false;
        pixels_.resize(size_t{4} * width_ * height_);
        frames_ = 1;
        return SUCCEEDED(last->CopyPixels(nullptr, width_ * 4, static_cast<UINT>(pixels_.size()), pixels_.data()));
    }

    // Draws frame `index` over the one before it. The first starts from nothing.
    bool Compose(UINT index) {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converted;
        ComPtr<IWICMetadataQueryReader> about;
        UINT w = 0, h = 0;
        if (FAILED(decoder_->GetFrame(index, &frame)) || FAILED(frame->GetMetadataQueryReader(&about)) || FAILED(frame->GetSize(&w, &h)) || !w || !h ||
            w > kMostPixels || h > kMostPixels || FAILED(factory_->CreateFormatConverter(&converted)) ||
            FAILED(converted->Initialize(frame.Get(), GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            return false;
        std::vector<uint8_t> part(size_t{4} * w * h);
        if (FAILED(converted->CopyPixels(nullptr, w * 4, static_cast<UINT>(part.size()), part.data()))) return false;

        // The frame before says what becomes of it: it stays (0 and 1), makes way for nothing (2), or for what was there (3).
        if (index == 0) std::fill(pixels_.begin(), pixels_.end(), uint8_t{0});
        else if (disposal_ == 2) {
            for (UINT y = at_.top; y < static_cast<UINT>(at_.bottom); ++y) memset(pixels_.data() + Offset(at_.left, y), 0, size_t{4} * (at_.right - at_.left));
        } else if (disposal_ == 3) pixels_ = before_;

        const UINT left = std::min(Number(about.Get(), L"/imgdesc/Left"), width_), top = std::min(Number(about.Get(), L"/imgdesc/Top"), height_);
        at_ = {static_cast<LONG>(left), static_cast<LONG>(top), static_cast<LONG>(std::min(left + w, width_)), static_cast<LONG>(std::min(top + h, height_))};
        disposal_ = Number(about.Get(), L"/grctlext/Disposal");
        const UINT hundredths = Number(about.Get(), L"/grctlext/Delay");
        delayMs_ = hundredths < 2 ? 100 : static_cast<int>(hundredths) * 10;  // as browsers do: nobody means 0
        if (disposal_ == 3) before_ = pixels_;
        for (UINT y = top; y < static_cast<UINT>(at_.bottom); ++y) {
            const uint8_t* from = part.data() + size_t{4} * w * (y - top);
            for (UINT x = left; x < static_cast<UINT>(at_.right); ++x, from += 4)
                if (from[3]) memcpy(pixels_.data() + Offset(x, y), from, 4);  // a GIF's pixels are there or they aren't
        }
        frame_ = index;
        return true;
    }
    size_t Offset(UINT x, UINT y) const { return size_t{4} * (size_t{y} * width_ + x); }

    static UINT Number(IWICMetadataQueryReader* about, const wchar_t* name) {
        PROPVARIANT value;
        PropVariantInit(&value);
        UINT out = 0;
        if (SUCCEEDED(about->GetMetadataByName(name, &value))) out = value.vt == VT_UI1 ? value.bVal : value.vt == VT_UI2 ? value.uiVal : value.vt == VT_BOOL ? value.boolVal != 0 : 0;
        PropVariantClear(&value);
        return out;
    }

    std::vector<uint8_t> file_, pixels_, before_;
    ComPtr<IWICImagingFactory> factory_;
    ComPtr<IWICStream> stream_;  // reads from file_
    ComPtr<IWICBitmapDecoder> decoder_;
    UINT width_ = 0, height_ = 0, frames_ = 0, frame_ = 0;
    RECT at_{};          // where the current frame was drawn
    UINT disposal_ = 0;  // and what's to become of it
    int delayMs_ = 0;
};

// Shows a PictureFile: whole, in the middle, as large as fits.
class IdlePicture {
public:
    // Reads the file, unless it's the one already there. One that can't be read is tried again every few seconds: it may be on
    // a drive that isn't there yet.
    bool Load(const std::wstring& path) {
        const uint64_t now = GetTickCount64();
        if (path == path_ && (loaded_ || now - triedMs_ < 5000)) return loaded_;
        path_ = path;
        triedMs_ = now;
        loaded_ = !path.empty() && file_.Open(path);
        texture_.Reset();
        changed_ = true;
        dueMs_ = now + (loaded_ ? file_.DelayMs() : 0);
        return loaded_;
    }
    // Lets go of the memory while a game is being shown.
    void Unload() {
        if (path_.empty()) return;
        path_.clear();
        loaded_ = false;
        file_.Close();
        texture_.Reset();
        srv_.Reset();
    }
    void DropDevice() {
        texture_.Reset();
        srv_.Reset();
        vs_.Reset();
        ps_.Reset();
        sampler_.Reset();
    }

    // True if it's time for the next frame of a GIF, which Draw then shows. Frames that are late are passed over.
    bool Step() {
        if (!loaded_ || !file_.Moves()) return false;
        const uint64_t now = GetTickCount64();
        bool stepped = false;
        for (int i = 0; now >= dueMs_ && i < 5; ++i) {
            if (!file_.Next()) return stepped;
            dueMs_ += file_.DelayMs();
            changed_ = stepped = true;
        }
        if (now >= dueMs_) dueMs_ = now + file_.DelayMs();  // far behind, as after the PC slept
        return stepped;
    }

    // Draws on a cleared target of this size, whose view turns linear light into sRGB.
    bool Draw(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, UINT width, UINT height) {
        if (!loaded_ || !width || !height || !Prepare(device)) return false;
        if (changed_) {
            ctx->UpdateSubresource(texture_.Get(), 0, nullptr, file_.pixels().data(), file_.width() * 4, 0);
            ctx->GenerateMips(srv_.Get());
            changed_ = false;
        }
        const float scale = std::min(static_cast<float>(width) / file_.width(), static_cast<float>(height) / file_.height());
        const float w = file_.width() * scale, h = file_.height() * scale;
        const D3D11_VIEWPORT vp{(width - w) / 2, (height - h) / 2, w, h, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, srv_.GetAddressOf());
        ctx->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        ctx->PSSetShaderResources(0, 1, &none);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        return true;
    }

private:
    template <class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    bool Prepare(ID3D11Device* device) {
        if (!ps_) {
            static constexpr char kShader[] = R"(
Texture2D picture : register(t0);
SamplerState filtering : register(s0);
void vs_main(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps_main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(picture.Sample(filtering, uv).rgb, 1); }
)";
            ComPtr<ID3DBlob> vs, ps, errors;
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "idle", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &errors)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "idle", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &errors)) ||
                FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) || FAILED(device->CreateSamplerState(&sd, &sampler_)) ||
                FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)))
                return false;
        }
        if (!texture_) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = file_.width();
            d.Height = file_.height();
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;  // all levels: a large image in a small window would sparkle
            srv_.Reset();
            if (FAILED(device->CreateTexture2D(&d, nullptr, &texture_)) || FAILED(device->CreateShaderResourceView(texture_.Get(), nullptr, &srv_))) {
                texture_.Reset();
                return false;
            }
            changed_ = true;
        }
        return true;
    }

    PictureFile file_;
    std::wstring path_;
    bool loaded_ = false, changed_ = false;
    uint64_t triedMs_ = 0, dueMs_ = 0;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11ShaderResourceView> srv_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11SamplerState> sampler_;
};

// Asks the player for a picture, on a thread of its own so that the viewer keeps drawing meanwhile. The answer comes as
// `message` to `window`, with a new std::wstring in lParam: the path, or empty if they changed their mind.
inline void AskForPicture(HWND owner, HWND window, UINT message) {
    std::thread([=] {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // sharp, unlike the viewer's own windows
        std::wstring path;
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
            {
                Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
                Microsoft::WRL::ComPtr<IShellItem> item;
                const COMDLG_FILTERSPEC kinds[] = {{L"Pictures and GIFs", L"*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp;*.tif;*.tiff"}, {L"All files", L"*.*"}};
                wchar_t* name = nullptr;
                if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
                    dialog->SetTitle(L"The picture to show while no game is running");
                    dialog->SetFileTypes(2, kinds);
                    if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
                        path = name;
                        CoTaskMemFree(name);
                    }
                }
            }
            CoUninitialize();
        }
        auto* answer = new std::wstring(std::move(path));
        if (!PostMessageW(window, message, 0, reinterpret_cast<LPARAM>(answer))) delete answer;
    }).detach();
}

}  // namespace pox
