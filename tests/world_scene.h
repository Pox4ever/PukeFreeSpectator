// Draws a world-locked test pattern from any camera, so a warp can be compared with the true view.
// By default everything is infinitely far away. With a wall distance, a patterned wall stands that far in front of the
// origin (at z = -distance), so cameras in different places see it from different angles, like two eyes do.
#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstring>

#include "../src/common/stabilizer.h"

class WorldScene {
public:
    bool Init(ID3D11Device* device) {
        static const char kShader[] = R"(
// place: position, wall distance. dim: darkens toward one side's edge like a lens does (x: -1 left, 1 right, 0 none;
// y: width in uv; z: brightness at the edge; w: width of a fully black mask at the edge). style.x: 1 for a
// non-repeating pattern, which motion measurement can't mistake for a shifted copy of itself. style.y: a vignette
// around the image's centre, as some games draw: brightness exp(-y d^2), d = 1 at the middle of each edge. style.z: the
// scene's darker parts are exactly black, as deep shadow is in some games (Into the Radius 2).
cbuffer Camera : register(b0) { float4 row0; float4 row1; float4 row2; float4 tans; float4 place; float4 dim; float4 style; };
float Hash(float3 p) { return frac(sin(dot(p, float3(127.1, 311.7, 74.7))) * 43758.5453); }
float Noise(float3 p) {  // value noise: smooth, and different everywhere
    const float3 i = floor(p), f = frac(p), u = f * f * (3 - 2 * f);
    return lerp(lerp(lerp(Hash(i), Hash(i + float3(1, 0, 0)), u.x), lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), u.x), u.y),
                lerp(lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), u.x), lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), u.x), u.y), u.z);
}
float3 Detail(float3 p) {
    const float a = 0.5 * Noise(p) + 0.3 * Noise(p * 2.7 + 11) + 0.2 * Noise(p * 7.1 + 23);
    const float b = 0.5 * Noise(p + 41) + 0.3 * Noise(p * 3.3 + 7) + 0.2 * Noise(p * 6.3 + 3);
    return float3(a, 0.5 * (a + b), b);
}
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs_main(uint id : SV_VertexID) {
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv.x * 2 - 1, 1 - o.uv.y * 2, 0, 1);
    return o;
}
float3 Scene(VsOut i) {
    float3 ray = float3(lerp(tans.x, tans.y, i.uv.x), lerp(tans.z, tans.w, i.uv.y), -1);
    float3 d = normalize(float3(dot(row0.xyz, ray), dot(row1.xyz, ray), dot(row2.xyz, ray)));
    if (place.w > 0 && d.z < -1e-4) {
        const float3 p = place.xyz + d * ((-place.w - place.z) / d.z);
        if (style.x > 0.5) return Detail(float3(p.xy * 12, 0.5));
        return float3(0.5 + 0.5 * sin(p.x * 25), 0.5 + 0.5 * sin(p.y * 25), 0.5 + 0.5 * sin((p.x + p.y) * 15));
    }
    if (style.x > 0.5) return Detail(d * 14);
    return float3(0.5 + 0.5 * sin(d.x * 30), 0.5 + 0.5 * sin(d.y * 30), 0.5 + 0.5 * sin((d.x + d.y) * 18));
}
float4 ps_main(VsOut i) : SV_Target {
    float3 c = Scene(i);
    if (style.z > 0.5 && dot(c, 1) < 1.2) c = 0;
    if (dim.x != 0) {
        const float fromEdge = dim.x > 0 ? 1 - i.uv.x : i.uv.x;
        c *= lerp(dim.z, 1, smoothstep(0, dim.y, fromEdge));
        if (fromEdge < dim.w) c = 0;  // a hard black mask right at the edge
    }
    if (style.y > 0) {
        const float2 d = (i.uv - 0.5) * 2;
        c *= exp(-style.y * dot(d, d));
    }
    return float4(c, 1);
}
)";
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3DBlob> vs, ps, errors;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "world", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &errors)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "world", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &errors)))
            return false;
        if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)))
            return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 28 * 4;
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        return SUCCEEDED(device->CreateBuffer(&cb, nullptr, &constants_));
    }

    // `position` and `wallDistance` only matter with a wall: without one, everything is infinitely far away.
    void Draw(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, D3D11_VIEWPORT vp, const pox::Quat& camera, const pox::TanFov& fov,
              const float* position = nullptr, float wallDistance = 0.0f, const float* edgeDim = nullptr, bool noise = false, float vignette = 0.0f, bool blackShadows = false) {
        const pox::Mat3 m = pox::ToMat3(camera);
        float data[28] = {m.m[0][0], m.m[0][1], m.m[0][2], 0, m.m[1][0], m.m[1][1], m.m[1][2], 0,
                          m.m[2][0], m.m[2][1], m.m[2][2], 0, fov.left,  fov.right, fov.up,    fov.down,
                          position ? position[0] : 0, position ? position[1] : 0, position ? position[2] : 0, wallDistance,
                          edgeDim ? edgeDim[0] : 0, edgeDim ? edgeDim[1] : 0, edgeDim ? edgeDim[2] : 1, edgeDim ? edgeDim[3] : 0,
                          noise ? 1.0f : 0.0f, vignette, blackShadows ? 1.0f : 0.0f, 0};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        std::memcpy(mapped.pData, data, sizeof(data));
        ctx->Unmap(constants_.Get(), 0);
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
        ctx->Draw(3, 0);
    }

private:
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
};
