// Viewer side of the capture: opens the layer's shared textures and hands out the newest frame, either as it is (Acquire,
// Release: the viewer) or as a copy (Next: the tests and measuring tools).
#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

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
        doneEvent_.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!doneEvent_.IsValid() || FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&done_)))) return false;
        return SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&opener_)));
    }

    struct Frame {
        FrameInfo info;
        ID3D11ShaderResourceView* srv;
        ID3D11Texture2D* texture;
        ID3D11ShaderResourceView* otherSrv;  // the other eye, or null; info.other describes it
    };

    // Returns true when a frame newer than the last call is ready to read. The pictures are the producer's own, not
    // copies: they stay as they are only until Release, which must follow once everything that reads them is issued.
    bool Acquire(SharedHeader* header, Frame* out) {
        if (!LetGo(0)) return false;  // the graphics card is still reading the last one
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
        claimed_ = header;
        marked_ = false;
        lastSeq_ = seq;
        const bool other = info.hasOther && others_[slot];
        context4_->Wait(fence_.Get(), info.fenceValue);
        out->info = info;
        out->info.hasOther = other ? 1 : 0;
        out->srv = srvs_[slot].Get();
        out->texture = textures_[slot].Get();
        out->otherSrv = other ? otherSrvs_[slot].Get() : nullptr;
        return true;
    }

    // Everything that reads the pictures has been issued. Calling it early, before drawing that doesn't need them, lets
    // go of the slot sooner; otherwise Release does it.
    void MarkRead() {
        if (!claimed_ || marked_) return;
        marked_ = SUCCEEDED(context4_->Signal(done_.Get(), ++doneValue_));
        context_->Flush();
    }

    // Gives the slot back to the producer once the graphics card is through with it, asleep until then. (It used to ask
    // over and over, which kept a processor core busy while a game had the graphics card full.) After 100 ms it goes on
    // without; the slot then stays claimed until a later Acquire finds it done.
    void Release() {
        MarkRead();
        LetGo(100);
    }

    // The same as Acquire, but with copies that stay valid until the next call, and nothing to release.
    bool Next(SharedHeader* header, Frame* out) {
        Frame shared{};
        if (!Acquire(header, &shared)) return false;
        const bool copied = MakeLocal(shared);
        if (copied) {
            Microsoft::WRL::ComPtr<ID3D11Resource> other;
            context_->CopyResource(local_.Get(), shared.texture);
            if (shared.otherSrv) {
                shared.otherSrv->GetResource(&other);
                context_->CopyResource(localOther_.Get(), other.Get());
            }
        }
        Release();
        *out = shared;
        out->srv = localSrv_.Get();
        out->texture = local_.Get();
        out->otherSrv = shared.otherSrv ? localOtherSrv_.Get() : nullptr;
        return copied;
    }

private:
    // Frees the claimed slot if the graphics card is through with it, or gets there within `ms`.
    bool LetGo(DWORD ms) {
        if (!claimed_) return true;
        const uint64_t start = GetTickCount64();
        while (marked_ && done_->GetCompletedValue() < doneValue_) {
            // The event may still go off for an earlier frame that wasn't waited out, hence the loop.
            const uint64_t waited = GetTickCount64() - start;
            if (waited >= ms || FAILED(done_->SetEventOnCompletion(doneValue_, doneEvent_.Get()))) return false;
            WaitForSingleObject(doneEvent_.Get(), static_cast<DWORD>(ms - waited));
        }
        InterlockedExchange(&claimed_->viewerReadingSlot, 0);
        claimed_ = nullptr;
        return true;
    }

    // Textures for Next's copies, like the shared ones.
    bool MakeLocal(const Frame& shared) {
        if (!local_ && !MakeCopyTarget(shared, &local_, &localSrv_)) return false;
        return !shared.otherSrv || localOther_ || MakeCopyTarget(shared, &localOther_, &localOtherSrv_);
    }
    bool MakeCopyTarget(const Frame& shared, Microsoft::WRL::ComPtr<ID3D11Texture2D>* texture, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>* srv) {
        D3D11_TEXTURE2D_DESC td{};
        shared.texture->GetDesc(&td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        shared.srv->GetDesc(&d);
        if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, texture->ReleaseAndGetAddressOf())) &&
            SUCCEEDED(device_->CreateShaderResourceView(texture->Get(), &d, srv->ReleaseAndGetAddressOf())))
            return true;
        texture->Reset();
        return false;
    }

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
        local_.Reset();
        localSrv_.Reset();
        localOther_.Reset();
        localOtherSrv_.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = static_cast<DXGI_FORMAT>(header->viewDxgiFormat);
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        for (UINT i = 0; i < kSlots; ++i) {
            textures_[i] = opened[i];
            if (FAILED(device_->CreateShaderResourceView(textures_[i].Get(), &d, srvs_[i].ReleaseAndGetAddressOf()))) return false;
        }
        fence_ = fence;
        // The other eye's textures exist only if the producer was asked for both eyes.
        bool haveOthers = true;
        for (UINT i = 0; i < kSlots; ++i) {
            others_[i].Reset();
            otherSrvs_[i].Reset();
            HANDLE h = nullptr;
            const std::wstring name = SharedObjectName(pid, generation, OtherSlotName(i).c_str());
            if (!haveOthers || FAILED(opener_->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &h))) {
                haveOthers = false;
                continue;
            }
            const HRESULT hr = device1_->OpenSharedResource1(h, IID_PPV_ARGS(&others_[i]));
            CloseHandle(h);
            haveOthers = SUCCEEDED(hr) && SUCCEEDED(device_->CreateShaderResourceView(others_[i].Get(), &d, &otherSrvs_[i]));
        }
        if (!haveOthers) {
            for (auto& t : others_) t.Reset();
            for (auto& v : otherSrvs_) v.Reset();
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
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvs_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> otherSrvs_[kSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> local_;  // Next's copies, made when it's first used
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> localOther_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> localOtherSrv_;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence_;  // the producer's: a frame's pictures are in place
    Microsoft::WRL::ComPtr<ID3D11Fence> done_;   // ours: the graphics card is through reading them
    Microsoft::WRL::Wrappers::Event doneEvent_;
    uint64_t doneValue_ = 0;
    SharedHeader* claimed_ = nullptr;  // where a slot is claimed, until it's given back
    bool marked_ = false;              // done_ has been told about the claimed frame
    LONG64 lastSeq_ = 0;
    int openGeneration_ = -1;
    DWORD openPid_ = 0;
};

}  // namespace pox
