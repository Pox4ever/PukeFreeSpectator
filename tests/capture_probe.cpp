// Measures how well captured frames line up with their poses in a real game, from either capture route.
// It records the picture's motion between frames next to each frame's pose, for later analysis.
// Usage: capture_probe <output.csv> [seconds] [--passive]. Starts when it sees the head moving.
// Close the viewer first, or pass --passive: it then only reads along with an open viewer, writing nothing to the shared
// memory. The s1-s4 columns compare each picture with the ones 1 to 4 frames earlier (0 = the very same picture): while
// the head moves, a 0 at s2 or s3 is a swapchain image copied before the game had drawn it anew.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <vector>

#include "../src/common/shared.h"
#include "../src/common/stabilizer.h"
#include "../src/viewer/capture_reader.h"
#include "../src/viewer/warp_renderer.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kW = 640, kH = 360, kGW = 320, kGH = 180, kSearch = 24;

double Sad(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int sx, int sy) {
    const int margin = kSearch + 4;
    long long total = 0;
    int n = 0;
    for (int y = margin; y < kGH - margin; y += 2) {
        for (int x = margin; x < kGW - margin; x += 2) {
            total += std::abs(static_cast<int>(a[y * kGW + x]) - static_cast<int>(b[(y + sy) * kGW + x + sx]));
            ++n;
        }
    }
    return static_cast<double>(total) / n;
}
double Parabola(double l, double m, double r) {
    const double d = l - 2 * m + r;
    return std::fabs(d) < 1e-9 ? 0.0 : 0.5 * (l - r) / d;
}
bool FindShift(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, float* dx, float* dy, float* score) {
    int bx = 0, by = 0;
    double best = 1e18;
    for (int sy = -kSearch; sy <= kSearch; ++sy) {
        for (int sx = -kSearch; sx <= kSearch; ++sx) {
            const double s = Sad(a, b, sx, sy);
            if (s < best) {
                best = s;
                bx = sx;
                by = sy;
            }
        }
    }
    *score = static_cast<float>(best);
    if (std::abs(bx) == kSearch || std::abs(by) == kSearch) return false;
    *dx = bx + static_cast<float>(Parabola(Sad(a, b, bx - 1, by), best, Sad(a, b, bx + 1, by)));
    *dy = by + static_cast<float>(Parabola(Sad(a, b, bx, by - 1), best, Sad(a, b, bx, by + 1)));
    return true;
}

// The same search inside one region, so things moving on their own (hands, held objects, enemies) only spoil their
// own region. The median over regions is then the camera's motion.
constexpr int kTilesX = 4, kTilesY = 3, kTileSearch = 12;
bool FindTileShift(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int tx, int ty, float* dx, float* dy) {
    const int x0 = std::max(kTileSearch + 2, tx * kGW / kTilesX), x1 = std::min(kGW - kTileSearch - 2, (tx + 1) * kGW / kTilesX);
    const int y0 = std::max(kTileSearch + 2, ty * kGH / kTilesY), y1 = std::min(kGH - kTileSearch - 2, (ty + 1) * kGH / kTilesY);
    auto sad = [&](int sx, int sy) {
        long long total = 0;
        for (int y = y0; y < y1; y += 2)
            for (int x = x0; x < x1; x += 2) total += std::abs(static_cast<int>(a[y * kGW + x]) - static_cast<int>(b[(y + sy) * kGW + x + sx]));
        return static_cast<double>(total);
    };
    // A region without detail can't say how it moved.
    long long contrast = 0;
    for (int y = y0; y < y1; y += 2)
        for (int x = x0 + 2; x < x1; x += 2) contrast += std::abs(static_cast<int>(a[y * kGW + x]) - static_cast<int>(a[y * kGW + x - 2]));
    if (contrast < static_cast<long long>((x1 - x0) * (y1 - y0) / 4) * 2) return false;
    int bx = 0, by = 0;
    double best = 1e18;
    for (int sy = -kTileSearch; sy <= kTileSearch; ++sy)
        for (int sx = -kTileSearch; sx <= kTileSearch; ++sx) {
            const double s = sad(sx, sy);
            if (s < best) {
                best = s;
                bx = sx;
                by = sy;
            }
        }
    if (std::abs(bx) == kTileSearch || std::abs(by) == kTileSearch) return false;
    *dx = bx + static_cast<float>(Parabola(sad(bx - 1, by), best, sad(bx + 1, by)));
    *dy = by + static_cast<float>(Parabola(sad(bx, by - 1), best, sad(bx, by + 1)));
    return true;
}
float Median(std::vector<float> v) {
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    const double seconds = argc > 2 && _wtof(argv[2]) > 0 ? _wtof(argv[2]) : 20.0;
    const bool passive = argc > 2 && std::wcscmp(argv[argc - 1], L"--passive") == 0;
    setvbuf(stdout, nullptr, _IONBF, 0);

    pox::SharedMapping map;
    if (!map.Open()) {
        puts("could not open shared memory");
        return 1;
    }
    pox::SharedHeader* h = map.header();
    if (!passive) InterlockedExchange(&h->requestedEye, 0);
    const uint64_t deadline = GetTickCount64() + 180000;
    while (h->latestSeq == 0 || h->generation == 0) {
        if (!passive) InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64()));
        if (GetTickCount64() > deadline) {
            puts("no frames: no game is being captured");
            return 1;
        }
        Sleep(50);
    }

    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(h->adapterLuid, IID_PPV_ARGS(&adapter)))) return 1;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx))) return 1;
    pox::CaptureReader reader;
    pox::WarpRenderer warp;
    if (!reader.Init(device.Get(), adapter.Get()) || !warp.Init(device.Get())) return 1;

    D3D11_TEXTURE2D_DESC d{};
    d.Width = kW;
    d.Height = kH;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> target, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &target)) || FAILED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv))) return 1;
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return 1;

    FILE* csv = nullptr;
    if (_wfopen_s(&csv, argv[1], L"w") != 0 || !csv) return 1;
    // dx, dy: whole picture. mdx, mdy: median over regions, with `tiles` regions usable. r<i>x, r<i>y: each region, or
    // empty if it couldn't tell.
    fputs("t,seq,ok,dx,dy,score,qx,qy,qz,qw,tl,tr,tu,td,pid,px,py,pz,tiles,mdx,mdy", csv);
    for (int i = 0; i < kTilesX * kTilesY; ++i) fprintf(csv, ",r%dx,r%dy", i, i);
    fputs(",s1,s2,s3,s4\n", csv);

    puts("waiting for head movement...");
    std::vector<uint8_t> prev(kGW * kGH), gray(kGW * kGH);
    bool havePrev = false, started = false;
    const auto snapshot = std::make_unique<pox::SharedHeader>();
    std::vector<uint8_t> earlier[4];  // the pictures 1 to 4 sequence numbers back
    LONG64 earlierSeq[4] = {};
    pox::Quat lastQ{};
    LARGE_INTEGER freq, c0, c;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c0);
    double startT = 0;
    int frames = 0;
    for (;;) {
        if (!passive) InterlockedExchange64(&h->viewerTickMs, static_cast<LONG64>(GetTickCount64()));
        // Passive: the event would be taken from the viewer, and claiming a slot would undo the viewer's claim, so poll,
        // and read through a copy of the header. If the slot was written over meanwhile, drop the frame.
        if (passive) Sleep(1);
        else WaitForSingleObject(map.event(), 20);
        pox::CaptureReader::Frame frame{};
        if (passive) std::memcpy(snapshot.get(), h, sizeof(*h));
        const LONG64 seq = passive ? snapshot->latestSeq : h->latestSeq;
        if (!reader.Next(passive ? snapshot.get() : h, &frame) || (passive && h->latestSeq >= seq + pox::kSlots - 1)) {
            if (GetTickCount64() > deadline && !started) break;
            continue;
        }
        const pox::FrameInfo& f = frame.info;
        const pox::Quat q = pox::Normalize({f.orientation[0], f.orientation[1], f.orientation[2], f.orientation[3]});
        QueryPerformanceCounter(&c);
        const double t = static_cast<double>(c.QuadPart - c0.QuadPart) / static_cast<double>(freq.QuadPart);
        if (!started) {
            const float a = 2.0f * std::acos(std::min(1.0f, std::fabs(pox::Dot(q, lastQ))));
            lastQ = q;
            if (a * 57.3f > 0.3f && frames++ > 5) {
                started = true;
                startT = t;
                puts("capturing...");
            }
            if (!started) continue;
        }
        const pox::TanFov fov{f.tanLeft, f.tanRight, f.tanUp, f.tanDown};
        warp.Render(ctx.Get(), rtv.Get(), kW, kH, frame.srv, pox::ToMat3(pox::Quat{}), fov, fov, f.uMax, f.vMax);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        ctx->CopyResource(staging.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
        for (int y = 0; y < kGH; ++y) {
            const uint8_t* r0 = static_cast<uint8_t*>(m.pData) + (y * 2) * m.RowPitch;
            const uint8_t* r1 = r0 + m.RowPitch;
            for (int x = 0; x < kGW; ++x) {
                int total = 0;
                for (int k = 0; k < 2; ++k) total += r0[(x * 2 + k) * 4 + 1] + r1[(x * 2 + k) * 4 + 1];
                gray[y * kGW + x] = static_cast<uint8_t>(total / 4);
            }
        }
        ctx->Unmap(staging.Get(), 0);
        float dx = 0, dy = 0, score = 0;
        bool ok = false;
        float tdx[kTilesX * kTilesY], tdy[kTilesX * kTilesY];
        bool tok[kTilesX * kTilesY] = {};
        std::vector<float> xs, ys;
        if (havePrev) {
            ok = FindShift(prev, gray, &dx, &dy, &score);
            for (int ty = 0; ty < kTilesY; ++ty)
                for (int tx = 0; tx < kTilesX; ++tx) {
                    const int i = ty * kTilesX + tx;
                    tok[i] = FindTileShift(prev, gray, tx, ty, &tdx[i], &tdy[i]);
                    if (tok[i]) {
                        xs.push_back(tdx[i]);
                        ys.push_back(tdy[i]);
                    }
                }
        }
        double same[4] = {-1, -1, -1, -1};
        for (int k = 0; k < 4; ++k) {
            const LONG64 back = seq - earlierSeq[k];
            if (!earlier[k].empty() && back >= 1 && back <= 4) same[back - 1] = Sad(gray, earlier[k], 0, 0);
        }
        earlier[seq % 4] = gray;
        earlierSeq[seq % 4] = seq;
        prev.swap(gray);
        havePrev = true;
        const float mdx = xs.empty() ? dx : Median(xs), mdy = ys.empty() ? dy : Median(ys);
        fprintf(csv, "%.6f,%lld,%d,%.3f,%.3f,%.2f,%.6f,%.6f,%.6f,%.6f,%.4f,%.4f,%.4f,%.4f,%lu,%.5f,%.5f,%.5f,%zu,%.3f,%.3f", t - startT,
                static_cast<long long>(seq), ok ? 1 : 0, dx, dy, score, q.x, q.y, q.z, q.w, f.tanLeft, f.tanRight, f.tanUp, f.tanDown, h->producerPid,
                f.position[0], f.position[1], f.position[2], xs.size(), mdx, mdy);
        for (int i = 0; i < kTilesX * kTilesY; ++i) {
            if (tok[i]) fprintf(csv, ",%.3f,%.3f", tdx[i], tdy[i]);
            else fputs(",,", csv);
        }
        for (double v : same) v < 0 ? fputs(",", csv) : fprintf(csv, ",%.3f", v);
        fputs("\n", csv);
        if (t - startT > seconds) break;
    }
    fclose(csv);
    puts(started ? "done" : "no head movement seen");
    return started ? 0 : 1;
}
