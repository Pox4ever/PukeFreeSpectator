// Draws the captured eye from the stabilized camera with a rotation-only warp.
//
// With a second eye, the main eye stays the camera and covers the middle, untouched. The other eye fills only what the
// main eye can't see, on its outer side, blended in over a narrow band at the main eye's edge. Because the eyes are a few
// centimetres apart, nearby things would not line up at that join, so a compute shader searches for the depth at which
// the two images match best along the join and the other eye is drawn as if its strip were at that depth. That keeps
// the join steady for whatever is there (a wall, a hand), at the cost of slight doubling of things at other depths
// inside the strip. Distant scenery lines up either way.
#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

#include "../common/stabilizer.h"
#include "lens_mask.h"

namespace pox {

// A copy of a picture's used area with a full mip chain, for blurring and for the seam search. A picture that's drawn at
// half its size or smaller is copied at half its size (`half`): that saves three quarters of the copy's memory and most of
// the work, and looks better, since drawing from the full size would skip texels and make fine detail shimmer.
class MipCopy {
public:
    // Copies `srv`'s used area and builds the mips. False if this picture's format can't have mips made. `lens` is the shape
    // of the runtime's black mask, if it's known.
    bool Prepare(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, float uMax, float vMax, const LensMask* lens = nullptr, bool half = false) {
        using Microsoft::WRL::ComPtr;
        if (!srv) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        srv->GetDesc(&view);
        if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
        ComPtr<ID3D11Resource> resource;
        srv->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return false;
        D3D11_TEXTURE2D_DESC td{};
        texture->GetDesc(&td);
        if (td.SampleDesc.Count != 1) return false;
        const UINT width = std::clamp(static_cast<UINT>(td.Width * uMax + 0.5f), 1u, td.Width);
        const UINT height = std::clamp(static_cast<UINT>(td.Height * vMax + 0.5f), 1u, td.Height);

        const UINT skip = half && width % 2 == 0 && height % 2 == 0 ? 1u : 0u;  // an odd size has no exact half
        const bool newPicture = width != width_ || height != height_ || td.Format != format_ || view.Format != viewFormat_;
        if (newPicture) {
            extents_.Reset();  // the mask is learned again at the new size
            extentsSrv_.Reset();
            extentsUav_.Reset();
            width_ = width;
            height_ = height;
            format_ = td.Format;
            viewFormat_ = view.Format;
        }
        if (newPicture || skip != skip_) {
            texture_.Reset();
            srv_.Reset();
            ForgetSources();  // the coverage pass needs views of the new textures
            skip_ = skip;
            failed_ = true;
            ComPtr<ID3D11Device> device;
            ctx->GetDevice(&device);
            UINT support = 0;
            if (FAILED(device->CheckFormatSupport(view.Format, &support)) || !(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN)) return false;
            D3D11_TEXTURE2D_DESC d{};
            d.Width = width >> skip;
            d.Height = height >> skip;
            d.MipLevels = 0;  // full chain
            d.ArraySize = 1;
            d.Format = td.Format;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            if (FAILED(device->CreateTexture2D(&d, nullptr, &texture_))) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = view.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = static_cast<UINT>(-1);
            if (FAILED(device->CreateShaderResourceView(texture_.Get(), &sd, &srv_))) {
                texture_.Reset();
                return false;
            }
            texture_->GetDesc(&d);
            levels_ = d.MipLevels + skip;
            failed_ = false;
        }
        if (failed_) return false;
        if (!CopyWithCoverage(ctx, texture.Get(), td, view, width, height, lens)) {
            if (skip_) return Prepare(ctx, srv, uMax, vMax, lens, false);  // a plain copy can't change the size
            const D3D11_BOX box{0, 0, 0, width, height, 1};
            ctx->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, texture.Get(), D3D11CalcSubresource(view.Texture2D.MostDetailedMip, 0, td.MipLevels), &box);
            coverage_ = false;
        }
        ctx->GenerateMips(srv_.Get());
        return true;
    }
    ID3D11ShaderResourceView* srv() const { return srv_.Get(); }
    // The size and the mip levels are those of the full-size picture, also when its largest level is left out: then skip()
    // is 1, and level n is at n - 1 in srv().
    UINT width() const { return width_; }
    UINT height() const { return height_; }
    UINT levels() const { return levels_; }
    UINT skip() const { return skip_; }
    // Whether the copy's alpha says how much of each spot is picture (1) rather than the runtime's black mask (0).
    // Averaged down the mip chain, colour / alpha is then the picture's own colour with the mask left out, and a point in
    // the mask can be filled from the picture around it.
    bool coverage() const { return coverage_; }
    // How far out the picture reaches in every 4th row (see the shader below), and how many of those rows there are.
    ID3D11ShaderResourceView* extents() const { return extentsSrv_.Get(); }
    UINT extentRows() const { return (height_ + 3) / 4; }
    // Learn the mask afresh: the picture is now another eye's.
    void ForgetMask() { freshMask_ = true; }
    // Let go of the pictures copied from, which are the game's shared ones: holding on would keep them in video memory.
    void ForgetSources() {
        for (Source& s : sources_) s = {};
        rtv_.Reset();
    }

private:
    struct MaskConstants {
        UINT size[4];     // picture width and height, rows of extents, 1 to start over
        float creep[4];   // x: how far a row's extent shrinks back per frame, in texels, y: brighter than this isn't light
                          // leaked into the mask, z: 1 if the mask's shape is known, w: this much of the brightness beside
                          // it is half as bright to the eye
    };
    static DXGI_FORMAT NonSrgb(DXGI_FORMAT f) {
        switch (f) {
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
            default: return f;
        }
    }
    static bool Typeless(DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
               f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    }
    // Draws the used area into mip 0 with alpha = 1 where there's picture and 0 in the runtime's black mask.
    // Black alone doesn't say mask: deep shadow can be exactly black too, and filling that let the other eye's shifted
    // picture show through the middle (doubled stairs in Into the Radius 2). But the mask is fixed and reaches in from
    // the picture's sides. So for every 4th row, remember how far out the picture has ever been lit on each side; only
    // black beyond that (or within a few texels of it) is mask. A row widens at once and shrinks back very slowly, so a
    // dark scene doesn't grow the mask, while a full-screen flash that painted over it is forgotten in a few minutes.
    // Where SteamVR says what shape the mask has, that's used instead, as long as the picture is dark there. Games draw
    // glows over the mask too: in Blade & Sorcery on an Index, 1 to 20 of 255 beside a light, which passed for picture and
    // showed as black patches.
    // Raw (non-sRGB) views where the format allows, so the colours go across bit for bit. At half size four texels are
    // averaged into one, each with its own coverage, which has to happen in linear light as it does for the mips.
    bool CopyWithCoverage(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& td, const D3D11_SHADER_RESOURCE_VIEW_DESC& view,
                          UINT width, UINT height, const LensMask* lens) {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        if (!coverageReady_) {
            coverageReady_ = true;  // try once
            static const char kShader[] = R"(
cbuffer Mask : register(b0) { uint4 size; float4 creep; };
Texture2D src : register(t0);
StructuredBuffer<float2> extents : register(t1);    // per 4th row: the outermost lit texels, left and right,
                                                    // then x: how bright the picture's rim is against just inside it,
                                                    // then per 4th row: the same reach with a dark rim left out
RWStructuredBuffer<float2> learned : register(u0);
StructuredBuffer<float2> lens : register(t2);       // the mask's shape as SteamVR has it: LENS_ROWS rows, 0 to 1
#define LENS_ROWS 512
#define FITS (2 * size.z + 1)                       // learned[FITS]: how sure it is that the picture has that shape, and
                                                    // whether it's used (1)
float2 LensAt(float v) {
    const float f = saturate(v) * LENS_ROWS - 0.5;
    const int a = clamp((int)floor(f), 0, LENS_ROWS - 1), b = min(a + 1, LENS_ROWS - 1);
    return lerp(lens[a], lens[b], saturate(f - a));
}
// Does this picture have the mask SteamVR describes? A game may not draw it, or draw at another angle. Compares the
// brightness just outside and just inside its edge, all the way round: with a mask it drops there. How lit the mask is says
// little, since a torch behind it can shine all over it (Blade & Sorcery). Changes its mind only after a second of the
// same answer, and not at all while it's too dark to tell.
groupshared uint2 fitSums[64];
float Near(float x, int y) {
    float sum = 0;
    for (int i = 0; i < 4; ++i) {
        const float3 c = src.Load(int3(clamp((int)(x * size.x) + i * 3 - 4, 0, (int)size.x - 1), y, 0)).rgb;
        sum += max(c.r, max(c.g, c.b));
    }
    return sum / 4;
}
[numthreads(64, 1, 1)]
void cs_fits(uint k : SV_GroupIndex) {
    uint2 sum = 0;  // no drop, looked at
    if (creep.z > 0.5) {
        for (int j = 0; j < 8; ++j) {
            const float v = (k * 8 + j + 0.5) / 512;
            const float2 e = LensAt(v);
            const int y = min((int)(v * size.y), (int)size.y - 1);
            if (e.y - e.x < 0.1) continue;
            for (int s = 0; s < 2; ++s) {
                const float hidden = s == 0 ? e.x : 1 - e.y;
                if (hidden < 0.008) continue;
                const float o = hidden - min(0.012, hidden / 2), i = hidden + 0.012;
                const float outside = Near(s == 0 ? o : 1 - o, y), inside = Near(s == 0 ? i : 1 - i, y);
                if (max(outside, inside) > creep.y) sum += uint2(outside > creep.w * inside ? 1 : 0, 1);
            }
        }
    }
    fitSums[k] = sum;
    GroupMemoryBarrierWithGroupSync();
    if (k != 0) return;
    uint2 all_ = 0;
    for (int i = 0; i < 64; ++i) all_ += fitSums[i];
    const bool fits = all_.x * 2 < all_.y, dark = all_.y < 32;
    float2 now = 0;
    if (creep.z > 0.5 && size.w != 0) now = dark || fits ? 1 : 0;
    else if (creep.z > 0.5) {
        now = learned[FITS];
        if (!dark) now.x = saturate(now.x + (fits ? 1 : -1) / 60.0);
        now.y = now.x >= 1 ? 1 : now.x <= 0 ? 0 : now.y;
    }
    learned[FITS] = now;
}
bool Lit(int x, int y) { return any(src.Load(int3(x, y, 0)).rgb > 0); }
[numthreads(64, 1, 1)]
void cs_extents(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.z) return;
    const int w = size.x, y = min(id.x * 4 + 2, size.y - 1);
    if (learned[FITS].y > 0.5) {
        const float2 e = LensAt((y + 0.5) / size.y);
        learned[id.x] = float2(ceil(e.x * w), floor(e.y * w) - 1);
        return;
    }
    float2 now = float2(w, -1);  // nothing lit
    // Two lit texels together, so a stray one doesn't count.
    [loop] for (int l = 0; l < w; l += 2)
        if (Lit(l, y) && Lit(min(l + 1, w - 1), y)) { now.x = l; break; }
    if (now.x < w)
        [loop] for (int r = w - 1; r > now.x; r -= 2)
            if (Lit(r, y) && Lit(max(r - 1, 0), y)) { now.y = r; break; }
    if (size.w == 0) {
        const float2 was = learned[id.x];
        now = float2(min(now.x, was.x + creep.x), max(now.y, was.y - creep.x));
    }
    learned[id.x] = now;
}
// Some games' filters mix the black around the picture into its outermost texels (The Midnight Walk: about 30 of 3072,
// down to half as bright). Drawn beside the fill, that rim is a dark line around the picture, so where a picture has
// one, it's left out like the mask. Measured along both sides, and followed slowly.
#define RIM 0.0098                 // of the width; just under the first strip of the join's brightness profile
groupshared float2 rimSums[64];
[numthreads(64, 1, 1)]
void cs_rim(uint k : SV_GroupIndex) {
    const int w = size.x, in_ = (int)(RIM * w) + 8;
    const int r = (int)((k + 0.5) / 64 * size.z), y = min(r * 4 + 2, (int)size.y - 1);
    const float2 e = learned[r];
    float2 sum = 0;  // the rim, and just inside it
    if (e.y - e.x >= 0.25 * w) {
        for (int j = 0; j < 4; ++j) {
            sum.x += dot(src.Load(int3((int)e.x + 2 + j, y, 0)).rgb + src.Load(int3((int)e.y - 2 - j, y, 0)).rgb, float3(1, 1, 1));
            sum.y += dot(src.Load(int3((int)e.x + in_ + j, y, 0)).rgb + src.Load(int3((int)e.y - in_ - j, y, 0)).rgb, float3(1, 1, 1));
        }
    }
    rimSums[k] = sum;
    GroupMemoryBarrierWithGroupSync();
    if (k != 0) return;
    float2 all_ = 0;
    for (int i = 0; i < 64; ++i) all_ += rimSums[i];
    float rim = size.w == 0 ? learned[size.z].x : 1;
    if (all_.y > 5) rim = size.w == 0 ? lerp(rim, all_.x / all_.y, 0.02) : all_.x / all_.y;  // else too dark to tell
    learned[size.z] = float2(rim, 0);
}
// Per row, how far the picture reaches with its rim left out. The mask's edge can run almost level, so rows up to the
// rim's width above and below count too.
[numthreads(64, 1, 1)]
void cs_trim(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.z) return;
    const float rim = RIM * size.x * smoothstep(0.9, 0.8, learned[size.z].x);
    float2 reach = float2(-1, size.x);
    if (rim >= 1) {
        for (int k = -4; k <= 4; ++k) {
            const float2 e = learned[clamp((int)id.x + (int)round(k * rim / 16), 0, (int)size.z - 1)];
            reach = float2(max(reach.x, e.x + rim), min(reach.y, e.y - rim));
        }
        const float y = id.x * 4 + 2;
        if (y < rim || y > size.y - rim) reach = float2(size.x, -1);
    }
    learned[size.z + 1 + id.x] = reach;
}
bool InRim(float2 p) {
    const float2 reach = extents[size.z + 1 + min((uint)p.y / 4, size.z - 1)];
    return p.x < reach.x || p.x > reach.y;
}
float4 vs_main(uint id : SV_VertexID) : SV_Position { return float4(((id << 1) & 2) * 2.0 - 1, 1 - (id & 2) * 2.0, 0, 1); }
float4 Covered(float2 pos) {
    const float4 c = src.Load(int3(pos, 0));
    if (InRim(pos)) return float4(0, 0, 0, 0);
    if (extents[FITS].y > 0.5) {
        // The outermost two texels go too: filtered, they have some of the black in them.
        const float2 e = LensAt(pos.y / size.y) * size.x;
        return pos.x < e.x + 2 || pos.x > e.y - 2 ? float4(0, 0, 0, 0) : float4(c.rgb, 1);
    }
    if (any(c.rgb > 0)) return float4(c.rgb, 1);
    // Between two learned rows, the narrower one counts: the mask's edge can run almost level there.
    const float row = (floor(pos.y) - 2) / 4;
    const float2 a = extents[clamp((int)floor(row), 0, (int)size.z - 1)], b = extents[clamp((int)ceil(row), 0, (int)size.z - 1)];
    const float left = max(a.x, b.x), right = min(a.y, b.y);
    const float slack = 8;  // texels; the edge is only known to a few
    const bool mask = (left > 2 && pos.x < left + slack) || (right < size.x - 3.0 && pos.x > right - slack);
    return float4(0, 0, 0, mask ? 0 : 1);
}
float4 ps_main(float4 pos : SV_Position) : SV_Target { return Covered(pos.xy); }
float4 ps_half(float4 pos : SV_Position) : SV_Target {
    const float2 p = floor(pos.xy) * 2 + 0.5;
    return (Covered(p) + Covered(p + float2(1, 0)) + Covered(p + float2(0, 1)) + Covered(p + float2(1, 1))) / 4;
}
)";
            ComPtr<ID3DBlob> vs, ps, psHalf, cs, csRim, csTrim, csFits, errors;
            D3D11_BUFFER_DESC lb{};
            lb.ByteWidth = LensMask::kRows * 2 * sizeof(float);
            lb.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            lb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            lb.StructureByteStride = 2 * sizeof(float);
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = sizeof(MaskConstants);
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device->CreateBuffer(&cb, nullptr, &maskConstants_)) || FAILED(device->CreateBuffer(&lb, nullptr, &lensRows_)) ||
                FAILED(device->CreateShaderResourceView(lensRows_.Get(), nullptr, &lensRowsSrv_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "cs_fits", "cs_5_0", 0, 0, &csFits, &errors)) ||
                FAILED(device->CreateComputeShader(csFits->GetBufferPointer(), csFits->GetBufferSize(), nullptr, &csFits_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "cs_extents", "cs_5_0", 0, 0, &cs, &errors)) ||
                FAILED(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &csExtents_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "cs_rim", "cs_5_0", 0, 0, &csRim, &errors)) ||
                FAILED(device->CreateComputeShader(csRim->GetBufferPointer(), csRim->GetBufferSize(), nullptr, &csRim_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "cs_trim", "cs_5_0", 0, 0, &csTrim, &errors)) ||
                FAILED(device->CreateComputeShader(csTrim->GetBufferPointer(), csTrim->GetBufferSize(), nullptr, &csTrim_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &errors)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &errors)) ||
                FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
                FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)) ||
                FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "coverage", nullptr, nullptr, "ps_half", "ps_5_0", 0, 0, &psHalf, &errors)) ||
                FAILED(device->CreatePixelShader(psHalf->GetBufferPointer(), psHalf->GetBufferSize(), nullptr, &psHalf_)))
                vs_.Reset();
        }
        if (!vs_) return false;
        const DXGI_FORMAT raw = Typeless(td.Format) ? NonSrgb(view.Format) : view.Format;
        if (raw != rawFormat_) ForgetSources();
        rawFormat_ = raw;
        if (!rtv_) {
            const DXGI_FORMAT drawn = skip_ ? view.Format : raw;
            UINT support = 0;
            if (FAILED(device->CheckFormatSupport(drawn, &support)) || !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) return false;
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = drawn;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(device->CreateRenderTargetView(texture_.Get(), &rd, &rtv_))) return false;
        }
        const Source* const views = SourceViews(device.Get(), source, view, raw);
        if (!views) return false;
        ID3D11ShaderResourceView* const sourceSrv = views->srv.Get();
        const UINT rows = (height + 3) / 4;
        if (!extents_) {
            D3D11_BUFFER_DESC sb{};
            sb.ByteWidth = (2 * rows + 2) * 2 * sizeof(float);
            sb.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            sb.StructureByteStride = 2 * sizeof(float);
            if (FAILED(device->CreateBuffer(&sb, nullptr, &extents_)) || FAILED(device->CreateShaderResourceView(extents_.Get(), nullptr, &extentsSrv_)) ||
                FAILED(device->CreateUnorderedAccessView(extents_.Get(), nullptr, &extentsUav_))) {
                extents_.Reset();
                return false;
            }
            freshMask_ = true;
        }
        const bool lensKnown = lens && lens->reach.size() == 2 * LensMask::kRows;
        if (lensKnown && !(*lens == lens_)) {
            lens_ = *lens;
            ctx->UpdateSubresource(lensRows_.Get(), 0, nullptr, lens_.reach.data(), 0, 0);
        }
        // 24 of 255, as the picture is stored or in linear light.
        const bool linear = raw == DXGI_FORMAT_R16G16B16A16_FLOAT || NonSrgb(raw) != raw;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(maskConstants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        const MaskConstants mc{{width, height, rows, freshMask_ ? 1u : 0u}, {0.02f, linear ? 0.009f : 0.094f, lensKnown ? 1.0f : 0.0f, linear ? 0.22f : 0.5f}};
        std::memcpy(mapped.pData, &mc, sizeof(mc));
        ctx->Unmap(maskConstants_.Get(), 0);
        freshMask_ = false;
        ID3D11Buffer* maskCb = maskConstants_.Get();
        ID3D11ShaderResourceView* from[3] = {sourceSrv, nullptr, lensRowsSrv_.Get()};
        ID3D11UnorderedAccessView* to = extentsUav_.Get();
        ctx->CSSetShader(csFits_.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &maskCb);
        ctx->CSSetShaderResources(0, 3, from);
        ctx->CSSetUnorderedAccessViews(0, 1, &to, nullptr);
        ctx->Dispatch(1, 1, 1);
        ctx->CSSetShader(csExtents_.Get(), nullptr, 0);
        ctx->Dispatch((rows + 63) / 64, 1, 1);
        ctx->CSSetShader(csRim_.Get(), nullptr, 0);  // each reads what the one before wrote
        ctx->Dispatch(1, 1, 1);
        ctx->CSSetShader(csTrim_.Get(), nullptr, 0);
        ctx->Dispatch((rows + 63) / 64, 1, 1);
        ID3D11ShaderResourceView* noFrom[3] = {};
        ID3D11UnorderedAccessView* noTo = nullptr;
        ctx->CSSetShaderResources(0, 3, noFrom);
        ctx->CSSetUnorderedAccessViews(0, 1, &noTo, nullptr);
        ctx->CSSetShader(nullptr, nullptr, 0);

        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(width >> skip_), static_cast<float>(height >> skip_), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtv = rtv_.Get();
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(skip_ ? psHalf_.Get() : ps_.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[3] = {skip_ ? views->linear.Get() : sourceSrv, extentsSrv_.Get(), lensRowsSrv_.Get()};
        ctx->PSSetShaderResources(0, 3, srvs);
        ctx->PSSetConstantBuffers(0, 1, &maskCb);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* noSrvs[3] = {};
        ctx->PSSetShaderResources(0, 3, noSrvs);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        coverage_ = true;
        return true;
    }

    struct Source {
        ID3D11Texture2D* texture = nullptr;  // only compared, never used: the views hold it
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;     // its colours as they are stored
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> linear;  // and in linear light, for averaging them
    };
    // Views of `source` for the coverage pass. The game's pictures come round in turn, one shared texture per slot, so
    // each one's views are kept. A view holds its texture, so no other texture can turn up at the same address meanwhile.
    const Source* SourceViews(ID3D11Device* device, ID3D11Texture2D* source, D3D11_SHADER_RESOURCE_VIEW_DESC view, DXGI_FORMAT raw) {
        for (const Source& s : sources_)
            if (s.texture == source) return &s;
        Source& s = sources_[nextSource_++ % kSources];  // the oldest one goes
        s = {};
        if (FAILED(device->CreateShaderResourceView(source, &view, &s.linear))) return nullptr;
        view.Format = raw;
        if (FAILED(device->CreateShaderResourceView(source, &view, &s.srv))) return nullptr;
        s.texture = source;
        return &s;
    }

    static constexpr UINT kSources = 4;  // as many as there are slots
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    UINT width_ = 0, height_ = 0, levels_ = 1, skip_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN, viewFormat_ = DXGI_FORMAT_UNKNOWN;
    bool failed_ = false;
    bool coverage_ = false, coverageReady_ = false;
    bool freshMask_ = true;
    LensMask lens_;  // the mask's shape in lensRows_
    Microsoft::WRL::ComPtr<ID3D11Buffer> lensRows_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lensRowsSrv_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csFits_, csExtents_, csRim_, csTrim_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> maskConstants_, extents_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> extentsSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> extentsUav_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_, psHalf_;
    Source sources_[kSources];
    UINT nextSource_ = 0;
    DXGI_FORMAT rawFormat_ = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
};

class WarpRenderer {
public:
    static constexpr int kSeamRows = 48;  // ROWS in the shaders
    static constexpr int kTintRows = 24;
    static constexpr int kGlowRows = 96;
    static constexpr int kEdgeRows = 96;
    // Rows, this frame's rows, clarity, vignette, join shift, strips, blur, tint, glow, edge.
    static constexpr int kSeamFloats = 3 * kSeamRows + 3 + 16 + 1 + 3 * kTintRows + 3 * kGlowRows + kEdgeRows;
    // One eye's picture and where it looks.
    struct Eye {
        ID3D11ShaderResourceView* srv = nullptr;
        Mat3 fromOutput{};  // turns an output-camera ray into this eye's camera
        TanFov fov;
        float uMax = 1, vMax = 1;
        const LensMask* lens = nullptr;  // the shape of the runtime's black mask in this eye's picture, if known
    };
    // The other eye, which fills what the main eye can't see.
    struct SecondEye : Eye {
        Mat3 fromMain{};                  // turns a main-eye ray into this eye's camera
        float mainPosition[3] = {};       // the main eye's position in this eye's camera, in metres
        bool alignSeam = true;            // search for the depth that lines the eyes up at the join
        bool undoVignette = true;         // measure a game's own edge darkening and undo it, so the join doesn't show
        bool matchBlur = false;           // blur the other eye at the join as much as the main eye is blurred there
    };

    bool Init(ID3D11Device* device) {
        static const char kShader[] = R"(
cbuffer Warp : register(b0) {
    float4 row0;
    float4 row1;
    float4 row2;
    float4 outTan;    // left, right, up, down
    float4 srcTan;    // left, right, up, down
    float4 uvMax;
    float4 fill;      // x: edge fill on, yz: main picture size in texels, w: its smallest mip level
    float4 orow0;     // the other eye
    float4 orow1;
    float4 orow2;
    float4 otherTan;
    float4 otherUv;   // xy: used area, zw: size in texels
    float4 baseline;  // xyz: main eye position in the other eye's camera (m), w: other eye's smallest mip level
    float4 seam;      // x: join width in the main eye's uv, y: other eye present, z: use the measured depth, w: other can blur
    float4 rowSpan;   // xy: the span in the main eye's v that the join's rows cover, z: undo a measured vignette,
                      // w: 1 if the join is on the main eye's right edge, -1 on its left
    float4 cover;     // x: the main copy's alpha is coverage (picture 1, mask 0), y: the other copy's,
                      // zw: how many of the main and other copies' largest mip levels are left out
    float4 blur;      // x: blur the other eye at the join to match the main eye (BLUR)
};
Texture2D source : register(t0);
Texture2D other : register(t1);
StructuredBuffer<float> seamDepth : register(t2);  // [0, ROWS): inverse depth (1/m) of each row of the join
#define ROWS 48
#define VIGNETTE (3 * ROWS)                         // seamDepth[VIGNETTE]: the measured vignette strength,
                                                    // [VIGNETTE + 2]: how far inward the join starts
#define BLUR (3 * ROWS + 3 + 16)                    // seamDepth[BLUR]: the main eye's blur at the join, as a blur level
#define TINT (BLUR + 1)                             // seamDepth[TINT + 3 r + c]: log of main/other at the join, per colour
#define TINT_ROWS 24
#define GLOW (TINT + 3 * TINT_ROWS)                 // seamDepth[GLOW + 3 r + c]: what TintAt leaves at the join, in finer rows
#define GLOW_ROWS 96
#define EDGE (GLOW + 3 * GLOW_ROWS)                 // seamDepth[EDGE + r]: where the main eye's picture ends on the join's side
#define EDGE_ROWS 96
// How far in from its side the main eye's picture starts at height v, past the runtime's black mask, in its u. The mask
// can be round, so this differs a lot by height (an Index: 0.05 in the middle, 0.2 near the top).
float EdgeAt(float v) {
    const float f = saturate(v) * EDGE_ROWS - 0.5;
    const int a = clamp((int)floor(f), 0, EDGE_ROWS - 1), b = min(a + 1, EDGE_ROWS - 1);
    return lerp(seamDepth[EDGE + a], seamDepth[EDGE + b], saturate(f - a));
}
// The join's depth at height v of the main eye, between the two nearest rows.
float SeamDepthAt(float v) {
    const float f = saturate((v - rowSpan.x) / (rowSpan.y - rowSpan.x)) * ROWS - 0.5;
    const int a = clamp((int)floor(f), 0, ROWS - 1), b = min(a + 1, ROWS - 1);
    return lerp(seamDepth[a], seamDepth[b], saturate(f - a));
}
// What the other eye's colours are multiplied by at the join, at height v of the main eye, to match the main eye's.
float3 TintAt(float v) {
    const float f = saturate(v) * TINT_ROWS - 0.5;
    const int a = clamp((int)floor(f), 0, TINT_ROWS - 1), b = min(a + 1, TINT_ROWS - 1);
    const float3 low = float3(seamDepth[TINT + 3 * a], seamDepth[TINT + 3 * a + 1], seamDepth[TINT + 3 * a + 2]);
    const float3 high = float3(seamDepth[TINT + 3 * b], seamDepth[TINT + 3 * b + 1], seamDepth[TINT + 3 * b + 2]);
    return lerp(low, high, saturate(f - a));
}
SamplerState linearSampler : register(s0);
SamplerState mirrorSampler : register(s1);
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs_main(uint id : SV_VertexID) {
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv.x * 2 - 1, 1 - o.uv.y * 2, 0, 1);
    return o;
}
// A direction in an eye's camera to that eye's picture coordinates, or false if it points backward.
bool ToUv(float3 d, float4 tans, out float2 uv) {
    uv = float2(-1, -1);
    if (d.z > -1e-4) return false;
    const float2 t = d.xy / -d.z;
    uv = float2((t.x - tans.x) / (tans.y - tans.x), (tans.z - t.y) / (tans.z - tans.w));
    return true;
}
bool Inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
// Undoes a game's vignette (see cs_vignette): the brightness factor for a point of a picture, exp(a d^2) with d its
// distance from the picture's centre (1 at the middle of an edge). Past the edge, the fill samples the mirrored point,
// so that one counts. Capped at 3x, where an 8-bit picture's dark steps would start to show.
float Undo(float a, float2 uv) {
    const float2 d = (1 - abs(1 - abs(uv)) - 0.5) * 2;
    return min(exp(a * dot(d, d)), 3);
}
// A picture's colour at uv, and how much of that spot is picture rather than the runtime's black mask. With coverage
// in the copy's alpha, the colour leaves the mask out; without it, every spot counts as picture.
// Mip levels are always those of the full size; the copy may leave out its largest (`skip`), and then has none sharper.
float4 Look(Texture2D tex, float2 uv, float lod, bool covered, float skip) {
    const float4 s = tex.SampleLevel(linearSampler, uv, max(lod - skip, 0));
    return covered ? float4(s.a > 1e-4 ? s.rgb / s.a : float3(0, 0, 0), s.a) : float4(s.rgb, 1);
}
// The picture continued past its edge, and into the runtime's black mask, as a blur that gets softer farther out.
// xyz: the colour, w: about how far away the picture it came from is, in texels.
// Past the edge it starts from the mirror image. The mask (with coverage) counts as missing: each blur level fills what
// the sharper ones left open, as far as it has picture there. Everything fades from one level into the next: taking the
// first level with enough picture instead drew a line at each change, like cracked glass.
float4 Fill(Texture2D tex, float2 uv, float2 size, float lastMip, bool covered, float skip) {
    const float d = length(max(max(-uv, uv - 1), 0) * size);  // texels past the edge
    const float first = min(log2(1 + d * 0.4), min(lastMip, 7));
    float3 sum = 0;
    float open = 1, away = 0;
    for (float lod = first; lod <= lastMip && open > 0.004; lod += 1) {
        // Four taps, so the mip blocks don't show.
        const float2 h = 0.5 * exp2(lod) / size;
        float4 c = tex.SampleLevel(mirrorSampler, uv + float2(-h.x, -h.y), max(lod - skip, 0));
        c += tex.SampleLevel(mirrorSampler, uv + float2(h.x, -h.y), max(lod - skip, 0));
        c += tex.SampleLevel(mirrorSampler, uv + float2(-h.x, h.y), max(lod - skip, 0));
        c += tex.SampleLevel(mirrorSampler, uv + float2(h.x, h.y), max(lod - skip, 0));
        c *= 0.25;
        if (!covered) c.a = 1;
        const float take = open * smoothstep(0.1, 0.5, c.a);  // less is mostly rounding, in 8 bits
        if (take > 0) {
            sum += take * c.rgb / c.a;
            away += take * (exp2(lod) - exp2(first));
            open -= take;
        }
    }
    const float got = max(1 - open, 1e-4), far = saturate(d / (0.25 * max(size.x, size.y)));
    return float4(sum / got * (1 - 0.35 * far), d + away / got);
}
)"
                                      R"(
// What brings the main eye's light to the other eye's at the join, letting go over GLOW_WIDTH of the width inward. A glow
// around a light is drawn from what each eye sees, so it's brighter in one eye than in the other just there, which one
// correction per height (TintAt) can't follow. It's measured along the join only, where the two are lined up, and
// spreads over more of the height the further in. Comparing them everywhere drew stripes beside a near trunk, which
// stands in a different place in each eye.
#define GLOW_WIDTH 0.3
float3 GlowMatch(float v, float joinEdge) {
    const float fade = 1 - smoothstep(0, GLOW_WIDTH, joinEdge);
    if (fade <= 0) return 1;
    const float spread = max(1, 0.5 * max(joinEdge, 0) * GLOW_ROWS), at = v * GLOW_ROWS - 0.5;
    float3 sum = 0;
    float total = 0;
    for (int k = -6; k <= 6; ++k) {
        // Between rows, so moving over a row's edge doesn't show.
        const float f = at + k * spread / 2.5, w = exp(-0.5 * k * k / 6.25), base = floor(f);
        const int low = clamp((int)base, 0, GLOW_ROWS - 1), high = clamp((int)base + 1, 0, GLOW_ROWS - 1);
        const float3 x = float3(seamDepth[GLOW + 3 * low], seamDepth[GLOW + 3 * low + 1], seamDepth[GLOW + 3 * low + 2]);
        const float3 y = float3(seamDepth[GLOW + 3 * high], seamDepth[GLOW + 3 * high + 1], seamDepth[GLOW + 3 * high + 2]);
        sum += w * lerp(x, y, f - base);
        total += w;
    }
    return exp(sum / total * fade);
}
// The main eye's colour with the runtime's black mask left out of the filtering. Plain bilinear filtering beside the
// mask mixes in its black and draws a dark line along its edge. Black if every texel around is mask.
float3 SampleMainUnmasked(float2 uv) {
    const float2 p = uv * fill.yz - 0.5;
    const int2 b = (int2)floor(p);
    const float2 f = p - b;
    float3 sum = 0;
    float weight = 0;
    for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1);
        const float3 c = source.Load(int3(clamp(b + o, int2(0, 0), (int2)fill.yz - 1), 0)).rgb;
        const float w = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        // Only exact black counts as mask. Deep shadow can be nearly as dark, and leaving it out turned whole dark
        // patches black; texels that are exactly black in a shadow are black either way.
        if (max(c.r, max(c.g, c.b)) > 0) {
            sum += w * c;
            weight += w;
        }
    }
    return weight > 1e-4 ? sum / weight : float3(0, 0, 0);
}
float4 ps_main(VsOut i) : SV_Target {
    const float3 ray = float3(lerp(outTan.x, outTan.y, i.uv.x), lerp(outTan.z, outTan.w, i.uv.y), -1);
    float2 uv;
    const bool mainAhead = ToUv(float3(dot(row0.xyz, ray), dot(row1.xyz, ray), dot(row2.xyz, ray)), srcTan, uv);
    const bool inMain = mainAhead && Inside(uv);

    float2 ouv = float2(-1, -1);
    bool otherAhead = false;
    if (seam.y > 0.5) {
        const float q = seam.z > 0.5 ? SeamDepthAt(uv.y) : 0;
        const float3 d = float3(dot(orow0.xyz, ray), dot(orow1.xyz, ray), dot(orow2.xyz, ray)) + q * baseline.xyz;
        otherAhead = ToUv(d, otherTan, ouv);
    }
    const bool inOther = otherAhead && Inside(ouv);
    // The eyes are always compared without the game's edge darkening, whether or not it's undone in what's drawn:
    // it differs between them, and would pass for a different picture.
    const float a = seam.y > 0.5 && seam.w > 0.5 ? seamDepth[VIGNETTE] : 0;
    const float evenMain = a > 0 ? Undo(a, uv) : 1, evenOther = a > 0 ? Undo(a, ouv) : 1;
    const bool undo = rowSpan.z > 0.5;
    const float undoMain = undo ? evenMain : 1, undoOther = undo ? evenOther : 1;
    // How far in from the join's side of the main eye this is, and where its picture starts there.
    const float inward = rowSpan.w > 0 ? 1 - uv.x : uv.x;
    const float rim = seam.y > 0.5 && seam.w > 0.5 ? EdgeAt(uv.y) : 0;
    // What's left of the difference (the darkening isn't quite round, nor the same for every colour) is matched at the
    // join and let go of gradually, over a third of the main eye's width past it.
    float3 tint = 1;
    if (undo && seam.y > 0.5 && seam.w > 0.5 && mainAhead) {
        tint = exp(TintAt(uv.y) * (1 - smoothstep(0, 0.35, rim - inward)));
    }
    const bool coverMain = cover.x > 0.5, coverOther = cover.y > 0.5;
    // A point in a picture's mask counts as outside that picture: the other eye or the fill takes it.
    const float4 lookMain = inMain ? Look(source, uv * uvMax.xy, 0, coverMain, cover.z) : float4(0, 0, 0, 0);
    // A game may draw each eye's outer part blurred. Then the other eye is blurred as much at the join, back to sharp a
    // little past the main eye's edge, so something across the join doesn't show blurred beside sharp.
    float otherLod = 0;
    if (blur.x > 0.5 && seam.w > 0.5) {
        otherLod = seamDepth[BLUR] * (1 - smoothstep(0, 0.12, rim - inward));  // by how far past the main eye's edge
    }
    const float4 lookOther = inOther ? Look(other, ouv * otherUv.xy, otherLod, coverOther, cover.w) : float4(0, 0, 0, 0);
    const bool seesMain = inMain && lookMain.a > 0.5, seesOther = inOther && lookOther.a > 0.5;

    if (seesMain) {
        float3 c = lookMain.rgb;
        if (seesOther) {
            // Hand over to the other eye across a narrow band at the main eye's edge, so there's no hard line.
            // Measured with the undoing: past a steep darkening at the main eye's very edge, the join starts further in.
            const float shift = seam.w > 0.5 ? seamDepth[VIGNETTE + 2] : 0;
            const float joinEdge = inward - rim - shift;
            const float edgeX = min(joinEdge, 1 - inward);
            const float edge = min(edgeX, min(uv.y, 1 - uv.y));
            float keep = smoothstep(0, seam.x, edge);
            // The mask's edge can also run almost level, where the distance along the row says little.
            if (coverMain) keep *= smoothstep(0.5, 0.95, Look(source, uv * uvMax.xy, 4, true, cover.z).a);
            // The runtime's mask (what the lens can't show) is black, and blending into it would show as a dark bar
            // along the join. Both eyes see the same scene here, so where the main eye is much darker than the other,
            // hand over to the other eye. The comparison uses a light blur: a heavy one lets a black mask pixel next to
            // bright ones pass as bright enough.
            // With coverage the mask is already left out, and what's left to cover is a picture that darkens toward the
            // join, so only that side counts: elsewhere a dark pixel is just a shadow, and handing it over would show
            // the other eye's shifted picture in it.
            const float3 glow = undo && seam.w > 0.5 ? GlowMatch(uv.y, joinEdge) : float3(1, 1, 1);
            const float near = 1 - smoothstep(2 * seam.x, 4 * seam.x, coverMain ? joinEdge : edge);
            if ((near > 0 || keep < 1) && seam.w > 0.5) {
                if (fill.y > 0 && !coverMain) c = SampleMainUnmasked(uv);  // no coverage: leave the mask out by hand
                const float3 luma = float3(0.2126, 0.7152, 0.0722);
                const float mainLight = dot(Look(source, uv * uvMax.xy, 1, coverMain, cover.z).rgb, luma) * evenMain;
                const float otherLight = dot(Look(other, ouv * otherUv.xy, 1, coverOther, cover.w).rgb, luma) * evenOther;
                const float ratio = saturate(mainLight / max(otherLight, 0.02));
                // No per-pixel brightening: measured on Blade & Sorcery, the main eye doesn't darken toward its edge
                // (main/other 0.96 to 1.01 right up to it), and brightening by a per-pixel ratio only ever goes one
                // way, so the noise between two eyes' views added up to a light band. A game's own vignette is undone
                // as a whole instead (undoMain, undoOther), and the black mask is handled by handing over.
                keep *= lerp(1, smoothstep(0.25, 0.6, ratio), near);
                // Where the two still show different things after lining up (something nearer or farther than the
                // join's depth for this row), blending would draw it twice. Keep the main eye there instead, unless
                // it's too dark to use.
                if (keep < 1) {
                    const float3 m = Look(source, uv * uvMax.xy, 2, coverMain, cover.z).rgb * evenMain * glow;
                    const float3 o = Look(other, ouv * otherUv.xy, 2, coverOther, cover.w).rgb * evenOther * tint;
                    const float differ = dot(abs(m - o), float3(1, 1, 1)) / (dot(m + o, float3(1, 1, 1)) + 0.06);
                    keep = max(keep, smoothstep(0.2, 0.45, differ) * smoothstep(0.5, 0.8, lerp(1, ratio, near)));
                }
            }
            c *= undoMain * glow;
            if (keep < 1) c = lerp(lookOther.rgb * undoOther * tint, c, keep);
            return float4(c, 1);
        }
        return float4(c * undoMain, 1);
    }
    if (seesOther) return float4(lookOther.rgb * undoOther * tint, 1);
    if (fill.x < 0.5) return float4(0, 0, 0, 1);

    // Past both pictures, or in their masks: fill from both, mostly from whichever is closer, so there's no line where
    // the fill meets either picture or between the two.
    const float4 fromMain = mainAhead ? Fill(source, uv, fill.yz, fill.w, coverMain, cover.z) * float4(undoMain.xxx, 1) : float4(0, 0, 0, 1e6);
    if (!(otherAhead && seam.w > 0.5)) return float4(fromMain.rgb, 1);
    const float4 fromOther = Fill(other, ouv, otherUv.zw, baseline.w, coverOther, cover.w) * float4(undoOther * tint, 1);
    if (!mainAhead) return float4(fromOther.rgb, 1);
    const float apart = fromMain.w + fromOther.w;
    return float4(lerp(fromOther.rgb, fromMain.rgb, apart > 1e-3 ? fromOther.w / apart : 0.5), 1);
}
)";
        // The join is searched row by row: for each of ROWS rows along it, 64 depths from infinitely far to 25 cm are
        // tried and the one where both eyes agree best is kept, with how clear the answer was. A second pass smooths
        // the rows into each other (rows with nothing to go by, like plain sky, borrow from their neighbours and from
        // the join as a whole) and over time. One depth for the whole join can't fit a nearby barrel and the sky behind
        // it at once; per row it mostly can.
        static const char kSeamShader[] = R"(
cbuffer Seam : register(b0) {
    float4 r0;        // the other eye from the main eye; w: how many of the main copy's largest mip levels are left out
    float4 r1;        // w: the other copy's
    float4 r2;
    float4 mainTan;
    float4 otherTan;
    float4 mainUv;    // xy: used area, zw: the join's band, in the main eye's u
    float4 otherUv;   // xy: used area, zw: the rows' span in the main eye's v
    float4 base;      // xyz: main eye position in the other eye's camera (m), w: largest inverse depth tried
    float4 ctl;       // x: start over, y: mip level compared, z: how fast the result follows, w: the join is lined up
    float4 vig;       // vignette: x: mip level compared, y: how fast it follows, zw: strengths below z are ignored,
                      // above w applied in full
    float4 opts;      // yz: the main and other copies' alpha is coverage (picture 1, the runtime's mask 0),
                      // x: the main copy's width in texels, w: how many rows of extents it has (0: none)
};
Texture2D mainTex : register(t0);
Texture2D otherTex : register(t1);
StructuredBuffer<float2> extents : register(t2);  // the main copy's: how far out its picture reaches
SamplerState linearSampler : register(s0);
// [0, ROWS): inverse depth per row, as drawn. [ROWS, 2 ROWS): this frame's answer per row. [2 ROWS, 3 ROWS): how
// clear that answer was (0: no answer). [3 ROWS]: the vignette strength as drawn, [3 ROWS + 1]: as measured,
// [3 ROWS + 2]: how far inward the join starts, then the strips' brightness (PROFILE). Last, EDGE.
RWStructuredBuffer<float> result : register(u0);
#define CANDIDATES 64
#define ROWS 48
#define VIGNETTE (3 * ROWS)
#define EDGE (3 * ROWS + 3 + 16 + 1 + 3 * 24 + 3 * 96)
#define EDGE_ROWS 96
// Where the main eye's picture starts on the join's side, past the runtime's black mask, in its u, by height. Everything
// about the join is measured from there. A mask that was only learned from the picture can be wrong in a dark scene, so
// that one counts for less.
[numthreads(EDGE_ROWS, 1, 1)]
void cs_edge(uint row : SV_GroupIndex) {
    const uint rows = (uint)opts.w;
    float sum = 0, n = 0;
    if (rows > 0) {
        const bool joinOnRight = mainUv.z > 0.5;
        const float most = extents[2 * rows + 1].y > 0.5 ? 0.6 : 0.12;
        for (uint r = row * rows / EDGE_ROWS; r < max((row + 1) * rows / EDGE_ROWS, row * rows / EDGE_ROWS + 1); ++r) {
            const float2 e = extents[r], trimmed = extents[rows + 1 + r];
            sum += clamp((joinOnRight ? opts.x - 1 - min(e.y, trimmed.y) : max(e.x, trimmed.x)) / opts.x, 0, most);
            n += 1;
        }
    }
    result[EDGE + row] = n > 0 ? sum / n : 0;
}
float EdgeAt(float v) {
    const float f = saturate(v) * EDGE_ROWS - 0.5;
    const int a = clamp((int)floor(f), 0, EDGE_ROWS - 1), b = min(a + 1, EDGE_ROWS - 1);
    return lerp(result[EDGE + a], result[EDGE + b], saturate(f - a));
}
// The point of the main eye's picture that far in from where it starts, at height v.
float2 FromEdge(float e, float v) {
    e += EdgeAt(v);
    return float2(mainUv.z > 0.5 ? 1 - e : e, v);
}
// The two pictures at a mip level of their full size. A copy may leave out its largest level, and then has none sharper.
float4 MainAt(float2 uv, float lod) { return mainTex.SampleLevel(linearSampler, uv * mainUv.xy, max(lod - r0.w, 0)); }
float4 OtherAt(float2 uv, float lod) { return otherTex.SampleLevel(linearSampler, uv * otherUv.xy, max(lod - r1.w, 0)); }
// A picture's colour with the mask left out, and how much of that spot is picture.
float4 Seen(float4 s, bool covered) {
    return covered ? float4(s.a > 1e-4 ? s.rgb / s.a : float3(0, 0, 0), s.a) : float4(s.rgb, 1);
}
groupshared float cost[CANDIDATES];
// The game's own edge darkening (as measured and undone in the drawing): compared without it, since it darkens the two
// eyes differently at the same point and would outweigh what's in the picture.
float UndoAt(float a, float2 uv) {
    const float2 d = (uv - 0.5) * 2;
    return min(exp(a * dot(d, d)), 3);
}
[numthreads(CANDIDATES, 1, 1)]
void cs_rows(uint id : SV_GroupIndex, uint3 group : SV_GroupID) {
    const uint row = group.x;
    const float q = base.w * id / (CANDIDATES - 1);
    const float vignetteNow = result[VIGNETTE];
    // Each row compares a window two rows tall, so neighbouring rows overlap.
    const float centre = lerp(otherUv.z, otherUv.w, (row + 0.5) / ROWS), halfSpan = (otherUv.w - otherUv.z) / ROWS;
    float total = 0, n = 0;
    for (int j = 0; j < 6; ++j) {
        for (int k = 0; k < 16; ++k) {
            // From where the picture starts, but not the outermost 3%: without a mask known there, it may be one.
            const float v = centre + halfSpan * ((j + 0.5) / 3 - 1), start = max(EdgeAt(v) + 0.005, 0.03);
            const float2 uv = FromEdge(start - EdgeAt(v) + 0.17 * (k + 0.5) / 16, v);
            const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
            const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
            if (d.z > -1e-4) continue;
            const float2 t = d.xy / -d.z;
            const float2 ouv = float2((t.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - t.y) / (otherTan.z - otherTan.w));
            if (any(ouv < 0) || any(ouv > 1) || any(uv < 0) || any(uv > 1)) continue;
            const float4 sa = MainAt(uv, ctl.y);
            const float4 sb = OtherAt(ouv, ctl.y);
            float3 a = sa.rgb, b = sb.rgb;
            // The runtime's lens mask is pure black; it says nothing about depth, and nor does its blurred edge. Where
            // the copy knows the mask, that's left out, and dark parts of the picture count. Otherwise all that's
            // nearly black is left out with it.
            if (opts.y > 0.5 ? sa.a < 0.98 : max(a.r, max(a.g, a.b)) < 0.004) continue;
            if (opts.z > 0.5 ? sb.a < 0.98 : max(b.r, max(b.g, b.b)) < 0.004) continue;
            // Compared about as the eye sees brightness. In linear light a dark area (The Midnight Walk's black menu
            // with its text) counts for almost nothing beside bright fog, and the fog picked a depth far too near.
            a = sqrt(a * UndoAt(vignetteNow, uv));
            b = sqrt(b * UndoAt(vignetteNow, ouv));
            total += dot(abs(a - b), float3(1, 1, 1) / 3);
            n += 1;
        }
    }
    cost[id] = n >= 24 ? total / n : 1e9;  // too little overlap to judge
    GroupMemoryBarrierWithGroupSync();
    if (id != 0) return;
    int best = 0;
    float lowest = cost[0], sum = 0, valid = 0;
    for (int c = 0; c < CANDIDATES; ++c) {
        if (cost[c] < lowest) {
            lowest = cost[c];
            best = c;
        }
        if (cost[c] < 1e8) {
            sum += cost[c];
            valid += 1;
        }
    }
    float refined = best;
    if (best > 0 && best < CANDIDATES - 1 && cost[best - 1] < 1e8 && cost[best + 1] < 1e8) {
        const float a = cost[best - 1], b = cost[best + 1], curve = a - 2 * lowest + b;
        if (curve > 1e-6) refined += clamp(0.5 * (a - b) / curve, -0.5, 0.5);
    }
    // How much better the best depth fits than a typical one. Plain areas fit every depth about equally. A best fit at
    // the nearest depth tried isn't a fit but a slope (a brightness gradient the two eyes see differently), not an answer.
    const float clarity = valid >= CANDIDATES / 2 && best < CANDIDATES - 1 ? sum / valid - lowest : 0;
    result[ROWS + row] = base.w * refined / (CANDIDATES - 1);
    result[2 * ROWS + row] = clarity > 0.004 ? clarity : 0;
}
[numthreads(ROWS, 1, 1)]
void cs_smooth(uint row : SV_GroupIndex) {
    float globalSum = 0, globalWeight = 0, localSum = 0, localWeight = 0;
    for (int r = 0; r < ROWS; ++r) {
        const float w = result[2 * ROWS + r];
        globalSum += w * result[ROWS + r];
        globalWeight += w;
        const float k = r - (int)row;
        const float near = exp(-k * k / 8);  // about two rows either side
        localSum += near * w * result[ROWS + r];
        localWeight += near * w;
    }
    const float previous = result[row];
    if (globalWeight <= 0) {  // nothing anywhere to go by: keep the last answer
        if (ctl.x > 0.5) result[row] = 0;
        return;
    }
    // A weak pull toward the join as a whole, so rows with nothing of their own follow it.
    const float prior = 0.004;
    const float target = (localSum + prior * globalSum / globalWeight) / (localWeight + prior);
    result[row] = ctl.x > 0.5 ? target : lerp(previous, target, ctl.z);
}

)"
                                         R"(
// Some games darken each eye's picture toward its edges (Into the Radius 2: to about 0.6 at the middle of an edge).
// Each eye is darkened around its own picture's centre, so at the join the two eyes differ in brightness and the other
// eye's side shows as a lighter bar. Modelled as brightness exp(-a d^2), d the distance from the picture's centre (1 at
// the middle of an edge): then at any point both eyes see, log(main / other) = -a (d_main^2 - d_other^2). Fitted over
// a grid of points both eyes see, at a heavy blur, leaving out the black mask and then the points that fit worst
// (something nearer than the join's depth, light that differs between the eyes). Followed slowly, and ignored while
// small, since content alone moves it by about 0.15 either way in a game without a vignette.
#define GRID 32
#define POINTS (GRID * GRID)
#define THREADS 256
#define BINS 16                    // strips by distance from the main eye's edge on the join's side
#define BIN 0.01                   // each this wide, in the main eye's u
#define PROFILE_ROWS 32
#define MAX_SHIFT 0.1
#define PROFILE (VIGNETTE + 3)     // result[PROFILE + b]: main/other brightness of strip b, over time
groupshared float profileLog[BINS * PROFILE_ROWS];
groupshared float applied;
groupshared float pointLog[POINTS];
groupshared float pointSpread[POINTS];
groupshared float sumA[THREADS];
groupshared float sumB[THREADS];
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// Sums a and b over the group; every thread gets the totals in sumA[0], sumB[0].
void Total(uint t, float a, float b) {
    sumA[t] = a;
    sumB[t] = b;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = THREADS / 2; s > 0; s >>= 1) {
        if (t < s) {
            sumA[t] += sumA[t + s];
            sumB[t] += sumB[t + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
[numthreads(THREADS, 1, 1)]
void cs_vignette(uint t : SV_GroupIndex) {
    for (uint k = 0; k < POINTS / THREADS; ++k) {
        const uint i = t * (POINTS / THREADS) + k;
        pointLog[i] = 0;
        pointSpread[i] = 0;
        const float2 uv = (float2(i % GRID, i / GRID) + 0.5) / GRID;
        if (any(uv < 0.04) || any(uv > 0.96)) continue;
        const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
        const float q = ctl.w > 0.5 ? result[clamp((int)(uv.y * ROWS), 0, ROWS - 1)] : 0;  // the depth it's drawn at
        const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
        if (d.z > -1e-4) continue;
        const float2 tn = d.xy / -d.z;
        const float2 ouv = float2((tn.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - tn.y) / (otherTan.z - otherTan.w));
        if (any(ouv < 0.04) || any(ouv > 0.96)) continue;
        const float4 ms = Seen(MainAt(uv, vig.x), opts.y > 0.5), os = Seen(OtherAt(ouv, vig.x), opts.z > 0.5);
        if (min(ms.a, os.a) < 0.5) continue;
        const float m = Luma(ms.rgb), o = Luma(os.rgb);
        // Near the black mask a heavy blur is pulled down; a lighter look tells.
        const float m2 = Luma(MainAt(uv, 2).rgb);
        const float o2 = Luma(OtherAt(ouv, 2).rgb);
        if (min(min(m, o), min(m2, o2)) < 0.004) continue;
        const float2 dm = (uv - 0.5) * 2, dO = (ouv - 0.5) * 2;
        pointLog[i] = log(m / o);
        pointSpread[i] = dot(dm, dm) - dot(dO, dO);
    }
    GroupMemoryBarrierWithGroupSync();
    // Least squares for a, then again without the points that fit worst.
    float strength = 0, spread = 0;
    for (int round = 0; round < 2; ++round) {
        float yf = 0, ff = 0;
        for (uint k = 0; k < POINTS / THREADS; ++k) {
            const uint i = t * (POINTS / THREADS) + k;
            const float f = pointSpread[i], y = pointLog[i];
            if (f == 0 || (round == 1 && abs(y + strength * f) > 0.25)) continue;
            yf += y * f;
            ff += f * f;
        }
        Total(t, yf, ff);
        spread = sumB[0];
        strength = spread > 0 ? -sumA[0] / spread : 0;
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0) {
        const bool known = spread > 2;  // enough points at different distances from the two centres
        float measured = ctl.x > 0.5 ? 0 : result[VIGNETTE + 1];
        if (known) measured = lerp(measured, clamp(strength, -0.5, 2.0), vig.y);
        result[VIGNETTE + 1] = measured;
        applied = max(measured, 0) * smoothstep(vig.z, vig.w, measured);
        result[VIGNETTE] = applied;
    }
    GroupMemoryBarrierWithGroupSync();

    // Beyond that smooth shape, the outermost few percent of a picture can darken steeply (Into the Radius 2: the main
    // eye at half the other's brightness at its very edge, back to equal about 6% in). Brightening that much would
    // also brighten noise, so instead the join moves inward past it: the main eye's brightness against the other's,
    // vignette undone, by distance from its edge on the join's side, averaged along the whole join and over time. The
    // join starts after the outermost strip that is clearly darker than the strips further in.
    for (uint k = 0; k < (BINS * PROFILE_ROWS) / THREADS; ++k) {
        const uint i = t * ((BINS * PROFILE_ROWS) / THREADS) + k;
        profileLog[i] = 1e9;  // no sample
        const float e = (i % BINS + 0.5) * BIN;
        const float2 uv = FromEdge(e, 0.05 + 0.9 * (i / BINS + 0.5) / PROFILE_ROWS);
        const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
        const float q = ctl.w > 0.5 ? result[clamp((int)(uv.y * ROWS), 0, ROWS - 1)] : 0;
        const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
        if (d.z > -1e-4) continue;
        const float2 tn = d.xy / -d.z;
        const float2 ouv = float2((tn.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - tn.y) / (otherTan.z - otherTan.w));
        if (any(ouv < 0.02) || any(ouv > 0.98)) continue;
        const float2 dm = (uv - 0.5) * 2, dO = (ouv - 0.5) * 2;
        const float4 os = Seen(OtherAt(ouv, 3), opts.z > 0.5);
        if (os.a < 0.5) continue;
        const float m = Luma(Seen(MainAt(uv, 3), opts.y > 0.5).rgb) * exp(applied * dot(dm, dm));
        const float o = Luma(os.rgb) * exp(applied * dot(dO, dO));
        const float4 near = MainAt(uv, 1);
        const float m1 = Luma(near.rgb);
        if (opts.y > 0.5 && near.a < 0.5) {  // left out of the picture (its dark rim, or the mask)
            profileLog[i] = 2e9;
            continue;
        }
        if (min(min(m, o), m1) < 0.004) continue;  // the black mask, or nothing to go by
        profileLog[i] = clamp(log(m / o), -1.5, 0.7);
    }
    GroupMemoryBarrierWithGroupSync();
    if (t != 0) return;
    float profile[BINS];
    bool known[BINS];
    for (int b = 0; b < BINS; ++b) {
        float sum = 0, n = 0, out_ = 0;
        for (int r = 0; r < PROFILE_ROWS; ++r) {
            const float v = profileLog[r * BINS + b];
            if (v > 1.5e9) out_ += 1;
            if (v < 1e8) {
                sum += v;
                n += 1;
            }
        }
        const float previous = ctl.x > 0.5 ? 1 : result[PROFILE + b];
        profile[b] = n >= 8 ? lerp(previous, exp(sum / n), ctl.x > 0.5 ? 1 : vig.y) : previous;
        if (out_ > PROFILE_ROWS / 2) profile[b] = 0;  // the join starts past it
        result[PROFILE + b] = profile[b];
        known[b] = n >= 8 || out_ > PROFILE_ROWS / 2;
    }
    // Compared with the strips furthest in, which are past any edge darkening.
    const float reference = (profile[BINS - 1] + profile[BINS - 2] + profile[BINS - 3]) / 3;
    // Darkening at the edge reaches the edge. A dark strip with bright ones outside it is something in the scene, like a
    // near trunk that the other eye sees elsewhere.
    float shift = 0;
    for (int b = 0; b < BINS - 3; ++b) {
        if (!known[b]) continue;
        if (profile[b] >= 0.9 * reference) break;
        shift = (b + 1) * BIN;
    }
    result[VIGNETTE + 2] = min(shift, MAX_SHIFT);
}
)"
                                         R"(
// Some games draw each eye's outer part at lower resolution (The Midnight Walk: at the main eye's edge, 30-50% of the
// other eye's fine detail at the same place). Something across the join then shows blurred beside sharp, which reads as
// doubled. The blur level at which the other eye's fine detail matches the main eye's, just inside the main eye's edge
// along the whole join, followed slowly; the drawing blurs the other eye that much at the join.
#define BLUR (3 * ROWS + 3 + 16)
#define LEVELS 12                  // blur levels tried: 0, 0.25, ..., 2.75
#define BLUR_POINTS 256
groupshared float blurMain[BLUR_POINTS];
groupshared float blurOther[BLUR_POINTS * LEVELS];
[numthreads(BLUR_POINTS, 1, 1)]
void cs_blur(uint t : SV_GroupIndex) {
    blurMain[t] = 0;
    for (int l = 0; l < LEVELS; ++l) blurOther[t * LEVELS + l] = 0;
    // Four points across a strip just inside the edge (past the outermost bit, which touches the black mask), on 64 rows.
    const float e = 0.02 + 0.01 * (t % 4);
    const float2 uv = FromEdge(e, 0.05 + 0.9 * (t / 4 + 0.5) / 64);
    const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
    const float q = ctl.w > 0.5 ? result[clamp((int)(uv.y * ROWS), 0, ROWS - 1)] : 0;
    const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
    if (d.z < -1e-4) {
        const float2 tn = d.xy / -d.z;
        const float2 ouv = float2((tn.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - tn.y) / (otherTan.z - otherTan.w));
        if (all(ouv > 0.02) && all(ouv < 0.98)) {
            const float m0 = Luma(MainAt(uv, 0).rgb);
            const float m3 = Luma(MainAt(uv, 3).rgb);
            const float o3 = Luma(OtherAt(ouv, 3).rgb);
            if (min(min(m0, m3), o3) >= 0.004) {  // not the black mask
                // Fine detail: the picture against a heavy blur of it, relative to its brightness.
                blurMain[t] = abs(m0 - m3) / m3;
                for (int l = 0; l < LEVELS; ++l) {
                    const float o = Luma(OtherAt(ouv, 0.25 * l).rgb);
                    blurOther[t * LEVELS + l] = abs(o - o3) / o3;
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (t != 0) return;
    float mainSum = 0, others[LEVELS];
    for (int l = 0; l < LEVELS; ++l) others[l] = 0;
    for (uint p = 0; p < BLUR_POINTS; ++p) {
        mainSum += blurMain[p];
        for (int l = 0; l < LEVELS; ++l) others[l] += blurOther[p * LEVELS + l];
    }
    float level = ctl.x > 0.5 ? 0 : result[BLUR];
    if (others[0] > 2) {  // enough detail along the join to go by (not fog or sky)
        float found = 0.25 * (LEVELS - 1);
        if (others[0] <= mainSum) {
            found = 0;
        } else {
            for (int l = 1; l < LEVELS; ++l) {
                if (others[l] <= mainSum) {
                    found = 0.25 * (l - 1 + (others[l - 1] - mainSum) / max(others[l - 1] - others[l], 1e-6));
                    break;
                }
            }
        }
        level = lerp(level, found, ctl.x > 0.5 ? 1 : vig.y);
    }
    result[BLUR] = level;
}
)"
                                         R"(
// How the main eye's colours compare with the other's where one takes over from the other, by height: what undoing the
// vignette leaves. log(main / other) per colour, from sums over a strip just inside the main eye's edge at a heavy
// blur, smoothed over neighbouring heights and followed over about half a second.
#define TINT (BLUR + 1)
#define TINT_ROWS 24
groupshared float3 tintMain[TINT_ROWS];
groupshared float3 tintOther[TINT_ROWS];
[numthreads(TINT_ROWS, 1, 1)]
void cs_tint(uint row : SV_GroupIndex) {
    const float a = result[VIGNETTE], shift = result[VIGNETTE + 2];
    float3 sumMain = 0, sumOther = 0;
    for (int j = 0; j < 4; ++j) {
        for (int k = 0; k < 8; ++k) {
            const float e = shift + 0.005 + 0.04 * (k + 0.5) / 8;
            const float2 uv = FromEdge(e, (row + (j + 0.5) / 4) / TINT_ROWS);
            const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
            const float q = ctl.w > 0.5 ? result[clamp((int)(uv.y * ROWS), 0, ROWS - 1)] : 0;
            const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
            if (d.z > -1e-4) continue;
            const float2 tn = d.xy / -d.z;
            const float2 ouv = float2((tn.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - tn.y) / (otherTan.z - otherTan.w));
            if (any(ouv < 0.02) || any(ouv > 0.98)) continue;
            const float4 m = MainAt(uv, 3), o = OtherAt(ouv, 3);
            if (opts.y > 0.5 ? m.a < 0.98 : Luma(m.rgb) < 0.004) continue;
            if (opts.z > 0.5 ? o.a < 0.98 : Luma(o.rgb) < 0.004) continue;
            sumMain += m.rgb * UndoAt(a, uv);
            sumOther += o.rgb * UndoAt(a, ouv);
        }
    }
    tintMain[row] = sumMain;
    tintOther[row] = sumOther;
    GroupMemoryBarrierWithGroupSync();
    float3 nearMain = 0, nearOther = 0;
    for (int r = 0; r < TINT_ROWS; ++r) {
        const float k = r - (int)row, w = exp(-k * k / 8);
        nearMain += w * tintMain[r];
        nearOther += w * tintOther[r];
    }
    // The small amount added to both keeps near-black, where a ratio means little, from being tinted.
    const float3 target = clamp(log((nearMain + 0.05) / (nearOther + 0.05)), -0.5, 0.5);
    for (int c = 0; c < 3; ++c) {
        const float previous = result[TINT + 3 * row + c];
        result[TINT + 3 * row + c] = ctl.x > 0.5 ? target[c] : lerp(previous, target[c], 0.03);
    }
}
// What that leaves right at the join, in finer rows and followed at once: log(other / main) per colour, 0 for a row
// where one of them shows only its mask.
#define GLOW (TINT + 3 * TINT_ROWS)
#define GLOW_ROWS 96
[numthreads(1, 1, 1)]
void cs_glow(uint3 id : SV_DispatchThreadID) {
    const float a = result[VIGNETTE], shift = result[VIGNETTE + 2];
    float3 sumMain = 0, sumOther = 0;
    float used = 0;
    for (int j = 0; j < 3; ++j) {
        const float v = (id.x + (j + 0.5) / 3) / GLOW_ROWS;
        const float t = v * TINT_ROWS - 0.5;
        const int low = clamp((int)floor(t), 0, TINT_ROWS - 1), high = min(low + 1, TINT_ROWS - 1);
        const float3 tint = exp(lerp(float3(result[TINT + 3 * low], result[TINT + 3 * low + 1], result[TINT + 3 * low + 2]),
                                     float3(result[TINT + 3 * high], result[TINT + 3 * high + 1], result[TINT + 3 * high + 2]), saturate(t - low)));
        for (int k = 0; k < 8; ++k) {
            const float e = shift + 0.005 + 0.025 * (k + 0.5) / 8;
            const float2 uv = FromEdge(e, v);
            const float3 ray = float3(lerp(mainTan.x, mainTan.y, uv.x), lerp(mainTan.z, mainTan.w, uv.y), -1);
            const float q = ctl.w > 0.5 ? result[clamp((int)(uv.y * ROWS), 0, ROWS - 1)] : 0;
            const float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray)) + q * base.xyz;
            if (d.z > -1e-4) continue;
            const float2 tn = d.xy / -d.z;
            const float2 ouv = float2((tn.x - otherTan.x) / (otherTan.y - otherTan.x), (otherTan.z - tn.y) / (otherTan.z - otherTan.w));
            if (any(ouv < 0.02) || any(ouv > 0.98)) continue;
            const float4 m = MainAt(uv, 3), o = OtherAt(ouv, 3);
            if (opts.y > 0.5 ? m.a < 0.98 : Luma(m.rgb) < 0.004) continue;
            if (opts.z > 0.5 ? o.a < 0.98 : Luma(o.rgb) < 0.004) continue;
            sumMain += m.rgb * UndoAt(a, uv);
            sumOther += o.rgb * UndoAt(a, ouv) * tint;
            used += 1;
        }
    }
    const float n = max(used, 1);
    const float3 target = clamp(log((sumOther / n + 0.01) / (sumMain / n + 0.01)), -0.45, 0.45) * saturate(used / 12);
    for (int c = 0; c < 3; ++c) {
        const float previous = result[GLOW + 3 * id.x + c];
        result[GLOW + 3 * id.x + c] = ctl.x > 0.5 ? target[c] : lerp(previous, target[c], 0.3);
    }
}
)";
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3DBlob> vs, ps, csEdge, csRows, csSmooth, csVignette, csBlur, csTint, csGlow, errors;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "warp", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &errors)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "warp", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_edge", "cs_5_0", 0, 0, &csEdge, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_rows", "cs_5_0", 0, 0, &csRows, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_smooth", "cs_5_0", 0, 0, &csSmooth, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_vignette", "cs_5_0", 0, 0, &csVignette, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_blur", "cs_5_0", 0, 0, &csBlur, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_tint", "cs_5_0", 0, 0, &csTint, &errors)) ||
            FAILED(D3DCompile(kSeamShader, sizeof(kSeamShader) - 1, "seam", nullptr, nullptr, "cs_glow", "cs_5_0", 0, 0, &csGlow, &errors)))
            return false;
        if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)) ||
            FAILED(device->CreateComputeShader(csEdge->GetBufferPointer(), csEdge->GetBufferSize(), nullptr, &csEdge_)) ||
            FAILED(device->CreateComputeShader(csRows->GetBufferPointer(), csRows->GetBufferSize(), nullptr, &csRows_)) ||
            FAILED(device->CreateComputeShader(csSmooth->GetBufferPointer(), csSmooth->GetBufferSize(), nullptr, &csSmooth_)) ||
            FAILED(device->CreateComputeShader(csVignette->GetBufferPointer(), csVignette->GetBufferSize(), nullptr, &csVignette_)) ||
            FAILED(device->CreateComputeShader(csBlur->GetBufferPointer(), csBlur->GetBufferSize(), nullptr, &csBlur_)) ||
            FAILED(device->CreateComputeShader(csTint->GetBufferPointer(), csTint->GetBufferSize(), nullptr, &csTint_)) ||
            FAILED(device->CreateComputeShader(csGlow->GetBufferPointer(), csGlow->GetBufferSize(), nullptr, &csGlow_)))
            return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Constants);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cb, nullptr, &constants_))) return false;
        cb.ByteWidth = sizeof(SeamConstants);
        if (FAILED(device->CreateBuffer(&cb, nullptr, &seamConstants_))) return false;
        D3D11_BUFFER_DESC sb{};
        sb.ByteWidth = kSeamFloats * sizeof(float);
        sb.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        sb.StructureByteStride = sizeof(float);
        const float zero[kSeamFloats] = {};
        const D3D11_SUBRESOURCE_DATA init{zero, 0, 0};
        if (FAILED(device->CreateBuffer(&sb, &init, &seamDepth_)) || FAILED(device->CreateShaderResourceView(seamDepth_.Get(), nullptr, &seamDepthSrv_)) ||
            FAILED(device->CreateUnorderedAccessView(seamDepth_.Get(), nullptr, &seamDepthUav_)))
            return false;
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&s, &sampler_))) return false;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_MIRROR;
        return SUCCEEDED(device->CreateSamplerState(&s, &mirrorSampler_));
    }

    // One eye. `sourceFromOutput` rotates an output-camera ray into the source eye's camera. With `fillEdges`, the area
    // past the captured image shows a blurred mirror image instead of black.
    void Render(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, UINT width, UINT height, ID3D11ShaderResourceView* srv,
                const Mat3& sourceFromOutput, const TanFov& output, const TanFov& source, float uMax, float vMax, bool fillEdges = false) {
        Eye main;
        main.srv = srv;
        main.fromOutput = sourceFromOutput;
        main.fov = source;
        main.uMax = uMax;
        main.vMax = vMax;
        Render(ctx, rtv, width, height, main, output, fillEdges, nullptr);
    }

    // The main eye, plus optionally the other eye for what the main eye can't see. `sourcesRead` is called once nothing
    // issued after it reads the eyes' own pictures: early if both were copied, else after drawing.
    void Render(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, UINT width, UINT height, const Eye& mainEye, const TanFov& output,
                bool fillEdges, const SecondEye* second, const std::function<void()>& sourcesRead = {}) {
        Constants c{};
        bool allCopied = false;
        Eye main = mainEye;
        // The two eyes' lens masks differ. Switching the main eye swaps their FOVs, in the very frame it takes effect.
        if (std::fabs(main.fov.left - lastMainFov_.left) > 0.01f || std::fabs(main.fov.right - lastMainFov_.right) > 0.01f) {
            mainCopy_.ForgetMask();
            otherCopy_.ForgetMask();
        }
        lastMainFov_ = main.fov;
        const bool half = HalfIsEnough(main, output, width, height);
        // Blurring and the seam search need mip chains, so both pictures are copied with mips then.
        if ((fillEdges || second) && mainCopy_.Prepare(ctx, main.srv, main.uMax, main.vMax, main.lens, half)) {
            main.srv = mainCopy_.srv();  // the copy holds just the used area, so it's sampled whole
            main.uMax = main.vMax = 1.0f;
            c.fill[0] = fillEdges ? 1.0f : 0.0f;
            c.fill[1] = static_cast<float>(mainCopy_.width());
            c.fill[2] = static_cast<float>(mainCopy_.height());
            c.fill[3] = static_cast<float>(mainCopy_.levels() - 1);
            c.cover[0] = mainCopy_.coverage() ? 1.0f : 0.0f;
            c.cover[2] = static_cast<float>(mainCopy_.skip());
            allCopied = true;
        } else {
            mainCopy_.ForgetSources();
        }
        ID3D11ShaderResourceView* otherSrv = nullptr;
        if (second && second->srv) {
            Eye o = *second;
            if (otherCopy_.Prepare(ctx, o.srv, o.uMax, o.vMax, o.lens, half)) {
                o.srv = otherCopy_.srv();
                o.uMax = o.vMax = 1.0f;
                c.otherUv[2] = static_cast<float>(otherCopy_.width());
                c.otherUv[3] = static_cast<float>(otherCopy_.height());
                c.baseline[3] = static_cast<float>(otherCopy_.levels() - 1);
                c.seam[3] = 1.0f;
                c.cover[1] = otherCopy_.coverage() ? 1.0f : 0.0f;
                c.cover[3] = static_cast<float>(otherCopy_.skip());
            } else {
                allCopied = false;
            }
            if (allCopied && sourcesRead) sourcesRead();
            otherSrv = o.srv;
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 3; ++k) c.orows[r][k] = o.fromOutput.m[r][k];
            SetTan(c.otherTan, o.fov);
            c.otherUv[0] = o.uMax;
            c.otherUv[1] = o.vMax;
            for (int i = 0; i < 3; ++i) c.baseline[i] = second->mainPosition[i];
            c.seam[0] = 0.03f;
            c.rowSpan[0] = 0.0f;
            c.rowSpan[1] = 1.0f;
            c.rowSpan[2] = second->undoVignette ? 1.0f : 0.0f;
            c.blur[0] = second->matchBlur ? 1.0f : 0.0f;
            c.rowSpan[3] = second->mainPosition[0] < 0 ? 1.0f : -1.0f;  // the other eye is to the right: join on that side
            c.seam[1] = 1.0f;
            c.seam[2] = second->alignSeam ? 1.0f : 0.0f;
            // Turning the lining up on or off changes what the slower measurements compare, so they start over.
            if (second->alignSeam != lastAlignSeam_) seamFresh_ = true;
            lastAlignSeam_ = second->alignSeam;
            Measure(ctx, main, o, *second);
            seamFresh_ = false;
        } else {
            seamFresh_ = true;  // start the search over when the other eye comes back
            otherCopy_.ForgetSources();
            if (allCopied && sourcesRead) sourcesRead();
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k) c.rows[r][k] = main.fromOutput.m[r][k];
        SetTan(c.outTan, output);
        SetTan(c.srcTan, main.fov);
        c.uvMax[0] = main.uMax;
        c.uvMax[1] = main.vMax;
        std::memcpy(mapped.pData, &c, sizeof(c));
        ctx->Unmap(constants_.Get(), 0);

        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
        ID3D11SamplerState* samplers[2] = {sampler_.Get(), mirrorSampler_.Get()};
        ctx->PSSetSamplers(0, 2, samplers);
        ID3D11ShaderResourceView* views[3] = {main.srv, otherSrv, seamDepthSrv_.Get()};
        ctx->PSSetShaderResources(0, 3, views);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* none[3] = {};
        ctx->PSSetShaderResources(0, 3, none);
        if (!allCopied && sourcesRead) sourcesRead();
    }

    // Whether the last pictures were copied at half their size. For tests only.
    bool CopiedAtHalf() const { return mainCopy_.srv() && mainCopy_.skip() == 1; }
    // The inverse depth (1/m) the join is currently drawn at (the median over its rows), read back from the GPU. For
    // tests only: it waits.
    // Each row's inverse depth as drawn, and how clear this frame's answer for it was (0: none). For tests only: it waits.
    bool ReadSeamRows(ID3D11DeviceContext* ctx, float depth[kSeamRows], float clarity[kSeamRows]) {
        float all[kSeamFloats];
        if (!ReadMeasurements(ctx, all)) return false;
        std::memcpy(depth, all, kSeamRows * sizeof(float));
        std::memcpy(clarity, all + 2 * kSeamRows, kSeamRows * sizeof(float));
        return true;
    }
    // The blur level the other eye gets at the join (with matchBlur). For tests only: it waits.
    float ReadBlurLevel(ID3D11DeviceContext* ctx) {
        float all[kSeamFloats];
        return ReadMeasurements(ctx, all) ? all[3 * kSeamRows + 3 + 16] : -1;
    }
    float ReadSeamDepth(ID3D11DeviceContext* ctx) {
        float all[kSeamFloats];
        if (!ReadMeasurements(ctx, all)) return -1;
        std::nth_element(all, all + kSeamRows / 2, all + kSeamRows);
        return all[kSeamRows / 2];
    }
    // The vignette strength being undone, as measured before ignoring small values, and how far inward the join starts
    // (in the main eye's u). For tests only: it waits.
    bool ReadVignette(ID3D11DeviceContext* ctx, float* applied, float* measured, float* shift = nullptr, float strips[16] = nullptr) {
        float all[kSeamFloats];
        if (!ReadMeasurements(ctx, all)) return false;
        *applied = all[3 * kSeamRows];
        *measured = all[3 * kSeamRows + 1];
        if (shift) *shift = all[3 * kSeamRows + 2];
        if (strips) std::memcpy(strips, all + 3 * kSeamRows + 3, 16 * sizeof(float));
        return true;
    }

private:
    bool ReadMeasurements(ID3D11DeviceContext* ctx, float out[kSeamFloats]) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        D3D11_BUFFER_DESC d{};
        seamDepth_->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
        if (FAILED(device->CreateBuffer(&d, nullptr, &staging))) return false;
        ctx->CopyResource(staging.Get(), seamDepth_.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        std::memcpy(out, m.pData, kSeamFloats * sizeof(float));
        ctx->Unmap(staging.Get(), 0);
        return true;
    }

private:
    // Whether the main eye's picture has at least two texels for every pixel it's drawn at, each way. It takes a little less
    // to go back to the full size, so that a size right at the limit doesn't switch back and forth.
    bool HalfIsEnough(const Eye& main, const TanFov& output, UINT width, UINT height) {
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        if (main.srv) main.srv->GetResource(&resource);
        if (!resource || FAILED(resource.As(&texture)) || width == 0 || height == 0) return false;
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        const float across = d.Width * main.uMax / (main.fov.right - main.fov.left) * (output.right - output.left) / width;
        const float down = d.Height * main.vMax / (main.fov.up - main.fov.down) * (output.up - output.down) / height;
        half_ = std::min(across, down) >= (half_ ? 1.9f : 2.0f);
        return half_;
    }
    static void SetTan(float out[4], const TanFov& f) {
        out[0] = f.left;
        out[1] = f.right;
        out[2] = f.up;
        out[3] = f.down;
    }

    // The join's depth per row (if lining up) and the game's vignette (if undoing it), from the two pictures.
    void Measure(ID3D11DeviceContext* ctx, const Eye& main, const Eye& other, const SecondEye& second) {
        SeamConstants s{};
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k) s.rows[r][k] = second.fromMain.m[r][k];
        s.rows[0][3] = main.srv == mainCopy_.srv() ? static_cast<float>(mainCopy_.skip()) : 0.0f;
        s.rows[1][3] = other.srv == otherCopy_.srv() ? static_cast<float>(otherCopy_.skip()) : 0.0f;
        SetTan(s.mainTan, main.fov);
        SetTan(s.otherTan, other.fov);
        s.mainUv[0] = main.uMax;
        s.mainUv[1] = main.vMax;
        // The join is on the main eye's side toward the other eye. Its position seen from the other eye says which.
        const bool otherIsToTheRight = second.mainPosition[0] < 0;
        s.mainUv[2] = otherIsToTheRight ? 0.80f : 0.03f;
        s.mainUv[3] = otherIsToTheRight ? 0.97f : 0.20f;
        s.otherUv[0] = other.uMax;
        s.otherUv[1] = other.vMax;
        s.otherUv[2] = 0.0f;  // the rows cover the main eye's whole height
        s.otherUv[3] = 1.0f;
        for (int i = 0; i < 3; ++i) s.base[i] = second.mainPosition[i];
        s.base[3] = 4.0f;  // 25 cm
        s.ctl[0] = seamFresh_ ? 1.0f : 0.0f;
        s.ctl[1] = 2.0f;
        s.ctl[2] = 0.15f;
        s.ctl[3] = second.alignSeam ? 1.0f : 0.0f;
        s.vig[0] = 5.0f;     // a heavy blur: the vignette is smooth, the picture isn't
        s.vig[1] = 0.015f;   // about a second to follow
        s.vig[2] = 0.15f;    // content alone moves it this much in a game without a vignette
        s.vig[3] = 0.3f;
        s.opts[1] = main.srv == mainCopy_.srv() && mainCopy_.coverage() ? 1.0f : 0.0f;
        s.opts[2] = other.srv == otherCopy_.srv() && otherCopy_.coverage() ? 1.0f : 0.0f;
        s.opts[0] = static_cast<float>(mainCopy_.width());
        s.opts[3] = s.opts[1] > 0 ? static_cast<float>(mainCopy_.extentRows()) : 0.0f;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(seamConstants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        std::memcpy(mapped.pData, &s, sizeof(s));
        ctx->Unmap(seamConstants_.Get(), 0);

        ctx->CSSetConstantBuffers(0, 1, seamConstants_.GetAddressOf());
        ID3D11ShaderResourceView* views[3] = {main.srv, other.srv, s.opts[3] > 0 ? mainCopy_.extents() : nullptr};
        ctx->CSSetShaderResources(0, 3, views);
        ctx->CSSetSamplers(0, 1, sampler_.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0, 1, seamDepthUav_.GetAddressOf(), nullptr);
        ctx->CSSetShader(csEdge_.Get(), nullptr, 0);
        ctx->Dispatch(1, 1, 1);
        if (second.alignSeam) {
            ctx->CSSetShader(csRows_.Get(), nullptr, 0);
            ctx->Dispatch(kSeamRows, 1, 1);
            ctx->CSSetShader(csSmooth_.Get(), nullptr, 0);  // reads what the rows pass wrote; D3D11 orders the passes
            ctx->Dispatch(1, 1, 1);
        }
        // Measured even when it isn't undone: lining the eyes up needs to know it.
        ctx->CSSetShader(csVignette_.Get(), nullptr, 0);
        ctx->Dispatch(1, 1, 1);
        if (second.undoVignette) {
            ctx->CSSetShader(csTint_.Get(), nullptr, 0);
            ctx->Dispatch(1, 1, 1);
            ctx->CSSetShader(csGlow_.Get(), nullptr, 0);
            ctx->Dispatch(kGlowRows, 1, 1);
        }
        if (second.matchBlur) {
            ctx->CSSetShader(csBlur_.Get(), nullptr, 0);
            ctx->Dispatch(1, 1, 1);
        }
        ID3D11UnorderedAccessView* noUav = nullptr;
        ID3D11ShaderResourceView* noViews[3] = {};
        ctx->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        ctx->CSSetShaderResources(0, 3, noViews);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    struct Constants {
        float rows[3][4];
        float outTan[4];
        float srcTan[4];
        float uvMax[4];
        float fill[4];
        float orows[3][4];
        float otherTan[4];
        float otherUv[4];
        float baseline[4];
        float seam[4];
        float rowSpan[4];
        float cover[4];
        float blur[4];
    };
    struct SeamConstants {
        float rows[3][4];
        float mainTan[4];
        float otherTan[4];
        float mainUv[4];
        float otherUv[4];
        float base[4];
        float ctl[4];
        float vig[4];
        float opts[4];
    };
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csEdge_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csRows_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csSmooth_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csVignette_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csBlur_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csTint_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csGlow_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> seamConstants_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> seamDepth_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> seamDepthSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> seamDepthUav_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> mirrorSampler_;
    MipCopy mainCopy_;
    MipCopy otherCopy_;
    bool seamFresh_ = true;
    bool lastAlignSeam_ = true;
    bool half_ = false;  // the copies are made at half size
    TanFov lastMainFov_{};
};

// Points both eyes at the stabilized `view`: the rotations Render needs, and where the main eye sits as seen from the
// other. Returns the FOV covering both eyes, seen from the main eye. Pictures and FOVs are left to the caller.
inline TanFov PlaceEyes(const Quat& mainPose, const float mainPosition[3], const Quat& otherPose, const float otherPosition[3], const Quat& view,
                        WarpRenderer::Eye* main, WarpRenderer::SecondEye* second) {
    main->fromOutput = ToMat3(Mul(Conj(mainPose), view));
    second->fromOutput = ToMat3(Mul(Conj(otherPose), view));
    second->fromMain = ToMat3(Mul(Conj(otherPose), mainPose));
    const float apart[3] = {mainPosition[0] - otherPosition[0], mainPosition[1] - otherPosition[1], mainPosition[2] - otherPosition[2]};
    Apply(ToMat3(Conj(otherPose)), apart, second->mainPosition);
    return UnionFov(main->fov, second->fov, ToMat3(Mul(Conj(mainPose), otherPose)));
}

}  // namespace pox
