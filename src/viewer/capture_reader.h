// Viewer side of the capture: opens the layer's shared textures and fetches the newest frame.
#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../common/shared.h"

namespace pox {

class CaptureReader {
public:
    // The D3D12 device only exists to open named objects, which D3D11 can't do for fences.
    bool Init(ID3D11Device* device, IDXGIAdapter* adapter) {
        using Microsoft::WRL::ComPtr;
        device_ = device;
        device_->GetImmediateContext(&context_);
        if (FAILED(device_.As(&device1_)) || FAILED(device_.As(&device5_)) || FAILED(context_.As(&context4_))) return false;
        D3D11_QUERY_DESC q{};
        q.Query = D3D11_QUERY_EVENT;
        if (FAILED(device_->CreateQuery(&q, &copyDone_))) return false;
        return SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&opener_)));
    }

    struct Frame {
        FrameInfo info;
        ID3D11ShaderResourceView* srv;
        ID3D11Texture2D* texture;
        ID3D11ShaderResourceView* otherSrv;  // the other eye, or null; info.other describes it
    };

    // Returns true when a frame newer than the last call is ready to read.
    bool Next(SharedHeader* header, Frame* out) {
        const LONG64 seq = header->latestSeq;
        if (seq == lastSeq_ || seq == 0) return false;
        UINT slot = static_cast<UINT>(seq % kSlots);
        FrameInfo info = header->frames[slot];
        if (info.generation != openGeneration_ || header->producerPid != openPid_) {
            if (!OpenTargets(header, info.generation)) return false;
        }
        // With a stuck fence nothing says when a copy is done, so take the oldest frame there is. In Into the Radius 2 a
        // copy landed 31 ms after its frame was published (44 at most, at 60 frames a second), always before the third
        // next frame. That slot is the next to be written, so it's only good until another frame is published.
        const bool stuck = fence_->GetCompletedValue() == kFenceStuck;
        if (stuck && !OlderFrame(header, kSlots - 1, &slot, &info)) return false;
        // Claim the slot, then make sure the layer hadn't already lapped us. The image and its pose must
        // come from the same frame, or the warp itself adds jitter.
        InterlockedExchange(&header->viewerReadingSlot, static_cast<LONG>(slot) + 1);
        if (header->latestSeq >= seq + (stuck ? 1 : kSlots - 1)) {
            InterlockedExchange(&header->viewerReadingSlot, 0);
            return false;
        }
        lastSeq_ = seq;
        const bool other = info.hasOther && others_[slot];
        context4_->Wait(fence_.Get(), info.fenceValue);
        context_->CopyResource(local_.Get(), textures_[slot].Get());
        if (other) context_->CopyResource(localOther_.Get(), others_[slot].Get());
        context_->End(copyDone_.Get());
        context_->Flush();
        const uint64_t start = GetTickCount64();
        while (context_->GetData(copyDone_.Get(), nullptr, 0, 0) == S_FALSE && GetTickCount64() - start < 100) Sleep(0);
        InterlockedExchange(&header->viewerReadingSlot, 0);
        out->info = info;
        out->info.hasOther = other ? 1 : 0;
        out->srv = localSrv_.Get();
        out->texture = local_.Get();
        out->otherSrv = other ? localOtherSrv_.Get() : nullptr;
        return true;
    }

private:
    // The frame `back` frames before the newest of the open generation. Sequence numbers can skip a slot, which then
    // holds an older frame, so the frames are ordered by their fence values, which only go up.
    bool OlderFrame(const SharedHeader* header, int back, UINT* slot, FrameInfo* info) const {
        FrameInfo frames[kSlots];
        for (UINT i = 0; i < kSlots; ++i) frames[i] = header->frames[i];
        for (UINT i = 0; i < kSlots; ++i) {
            if (frames[i].generation != openGeneration_ || frames[i].fenceValue == 0) continue;
            int newer = 0;
            for (const FrameInfo& f : frames) newer += f.generation == openGeneration_ && f.fenceValue > frames[i].fenceValue;
            if (newer != back) continue;
            *slot = i;
            *info = frames[i];
            return true;
        }
        return false;
    }

    // Opens another producer's textures. On failure (the header and the frame from different producers, for a moment
    // while two take turns), what was open stays open and usable, and nothing is marked as opened.
    bool OpenTargets(SharedHeader* header, int generation) {
        const DWORD pid = header->producerPid;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> opened[kSlots];
        for (UINT i = 0; i < kSlots; ++i) {
            HANDLE h = nullptr;
            const std::wstring name = SharedObjectName(pid, generation, SlotName(i).c_str());
            if (FAILED(opener_->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &h))) return false;
            const HRESULT hr = device1_->OpenSharedResource1(h, IID_PPV_ARGS(&opened[i]));
            CloseHandle(h);
            if (FAILED(hr)) return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Fence> fence;
        {
            HANDLE h = nullptr;
            if (FAILED(opener_->OpenSharedHandleByName(SharedObjectName(pid, generation, L"f").c_str(), GENERIC_ALL, &h))) return false;
            const HRESULT hr = device5_->OpenSharedFence(h, IID_PPV_ARGS(&fence));
            CloseHandle(h);
            if (FAILED(hr)) return false;
        }
        // Everything this producer needs is open: switch over. Past this point a failure leaves nothing marked open,
        // so the next frame tries again.
        openGeneration_ = -1;
        openPid_ = 0;
        for (UINT i = 0; i < kSlots; ++i) textures_[i] = opened[i];
        fence_ = fence;
        // The other eye's textures exist only if the producer was asked for both eyes.
        bool haveOthers = true;
        for (UINT i = 0; i < kSlots; ++i) {
            others_[i].Reset();
            HANDLE h = nullptr;
            const std::wstring name = SharedObjectName(pid, generation, OtherSlotName(i).c_str());
            if (!haveOthers || FAILED(opener_->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &h))) {
                haveOthers = false;
                continue;
            }
            const HRESULT hr = device1_->OpenSharedResource1(h, IID_PPV_ARGS(&others_[i]));
            CloseHandle(h);
            haveOthers = SUCCEEDED(hr);
        }
        if (!haveOthers)
            for (auto& t : others_) t.Reset();
        D3D11_TEXTURE2D_DESC td{};
        textures_[0]->GetDesc(&td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        localSrv_.Reset();
        local_.Reset();
        localOtherSrv_.Reset();
        localOther_.Reset();
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &local_))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = static_cast<DXGI_FORMAT>(header->viewDxgiFormat);
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(local_.Get(), &d, &localSrv_))) return false;
        if (haveOthers && (FAILED(device_->CreateTexture2D(&td, nullptr, &localOther_)) ||
                           FAILED(device_->CreateShaderResourceView(localOther_.Get(), &d, &localOtherSrv_)))) {
            for (auto& t : others_) t.Reset();
        }
        openGeneration_ = generation;
        openPid_ = pid;
        return true;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
    Microsoft::WRL::ComPtr<ID3D12Device> opener_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> textures_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> others_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> local_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> localOther_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localOtherSrv_;
    Microsoft::WRL::ComPtr<ID3D11Query> copyDone_;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence_;
    LONG64 lastSeq_ = 0;
    int openGeneration_ = -1;
    DWORD openPid_ = 0;
};

}  // namespace pox
