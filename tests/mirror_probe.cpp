// Measures how SteamVR's mirror image moves compared with the head poses SteamVR reports.
// It answers: how often does the image change, which pose matches it, and how late is the image?
// Usage: mirror_probe <output.csv> [seconds to capture]. Starts when it sees the head moving.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../src/viewer/steamvr_source.h"
#include "../src/viewer/warp_renderer.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kW = 640, kH = 360;       // GPU downscale target
constexpr int kGW = 320, kGH = 180;     // grayscale image used for matching

struct Tick {
    double t;
    pox::Quat latest, render;
    uint32_t frameIndex;
    uint32_t presents;
    bool changed;
    float dx, dy;  // image shift since the previous change, in matching pixels
};

double Now() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(freq.QuadPart);
}

// Sum of absolute differences over the central region for one candidate shift.
double Sad(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int sx, int sy) {
    const int margin = 28;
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

double Parabola(double left, double mid, double right) {
    const double d = left - 2 * mid + right;
    return std::fabs(d) < 1e-9 ? 0.0 : 0.5 * (left - right) / d;
}

// Finds how far the picture moved from a to b.
bool FindShift(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, float* dx, float* dy) {
    int bestX = 0, bestY = 0;
    double best = 1e18;
    for (int sy = -24; sy <= 24; ++sy) {
        for (int sx = -24; sx <= 24; ++sx) {
            const double s = Sad(a, b, sx, sy);
            if (s < best) {
                best = s;
                bestX = sx;
                bestY = sy;
            }
        }
    }
    if (std::abs(bestX) == 24 || std::abs(bestY) == 24) return false;
    *dx = bestX + static_cast<float>(Parabola(Sad(a, b, bestX - 1, bestY), best, Sad(a, b, bestX + 1, bestY)));
    *dy = bestY + static_cast<float>(Parabola(Sad(a, b, bestX, bestY - 1), best, Sad(a, b, bestX, bestY + 1)));
    return true;
}

// Rotation between two poses, expressed in the camera's own axes (radians).
void CameraDelta(const pox::Quat& from, const pox::Quat& to, double* yaw, double* pitch) {
    pox::Quat d = pox::Normalize(pox::Mul(pox::Conj(from), to));
    if (d.w < 0) d = {-d.x, -d.y, -d.z, -d.w};
    *pitch = 2.0 * d.x;
    *yaw = 2.0 * d.y;
}

double Correlate(const std::vector<double>& a, const std::vector<double>& b, double* gain) {
    double ma = 0, mb = 0;
    const size_t n = a.size();
    for (size_t i = 0; i < n; ++i) {
        ma += a[i];
        mb += b[i];
    }
    ma /= n;
    mb /= n;
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = 0; i < n; ++i) {
        sab += (a[i] - ma) * (b[i] - mb);
        saa += (a[i] - ma) * (a[i] - ma);
        sbb += (b[i] - mb) * (b[i] - mb);
    }
    if (gain) *gain = sbb > 0 ? sab / sbb : 0;
    return (saa > 0 && sbb > 0) ? sab / std::sqrt(saa * sbb) : 0;
}

double Sample(const std::vector<double>& ts, const std::vector<double>& vs, double t) {
    if (t <= ts.front()) return vs.front();
    if (t >= ts.back()) return vs.back();
    const size_t hi = std::lower_bound(ts.begin(), ts.end(), t) - ts.begin();
    const double f = (t - ts[hi - 1]) / std::max(1e-9, ts[hi] - ts[hi - 1]);
    return vs[hi - 1] + (vs[hi] - vs[hi - 1]) * f;
}

// Compares the image's motion with a pose series at many time offsets. A positive lag means the image
// shows where the head was that many milliseconds ago.
void Report(const char* name, const std::vector<double>& imgT, const std::vector<double>& imgAngle, const std::vector<double>& poseT,
            const std::vector<double>& poseAngle, FILE* out) {
    const double start = std::max(imgT.front(), poseT.front()) + 0.3, end = std::min(imgT.back(), poseT.back()) - 0.3;
    const double step = 0.005, window = 0.05;
    double bestCorr = -2, bestLag = 0, bestGain = 0, zeroCorr = 0, zeroGain = 0;
    for (int ms = -150; ms <= 300; ms += 2) {
        const double lag = ms * 0.001;
        std::vector<double> a, b;
        for (double t = start; t + window < end; t += step) {
            a.push_back(Sample(imgT, imgAngle, t + window) - Sample(imgT, imgAngle, t));
            b.push_back(Sample(poseT, poseAngle, t + window - lag) - Sample(poseT, poseAngle, t - lag));
        }
        double gain = 0;
        const double c = Correlate(a, b, &gain);
        if (c > bestCorr) {
            bestCorr = c;
            bestLag = ms;
            bestGain = gain;
        }
        if (ms == 0) {
            zeroCorr = c;
            zeroGain = gain;
        }
    }
    char line[256];
    sprintf_s(line, "%-14s best lag %+5.0f ms  corr %+.3f  gain %+.2f   |  at 0 ms: corr %+.3f  gain %+.2f\n", name, bestLag, bestCorr, bestGain, zeroCorr, zeroGain);
    fputs(line, stdout);
    fputs(line, out);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    const double seconds = argc > 2 ? _wtof(argv[2]) : 20.0;
    setvbuf(stdout, nullptr, _IONBF, 0);

    pox::SteamVrSource vr;
    const double connectUntil = Now() + 60;
    while (!vr.TryConnect()) {
        if (Now() > connectUntil) {
            puts("SteamVR is not running.");
            return 1;
        }
        Sleep(200);
    }
    LUID luid{};
    if (!vr.AdapterLuid(&luid)) return 1;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) return 1;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx))) return 1;
    pox::WarpRenderer warp;
    if (!warp.Init(device.Get())) return 1;

    D3D11_TEXTURE2D_DESC d{};
    d.Width = kW;
    d.Height = kH;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> downscaled, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &downscaled)) || FAILED(device->CreateRenderTargetView(downscaled.Get(), nullptr, &rtv))) return 1;
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return 1;

    FILE* csv = nullptr;
    if (_wfopen_s(&csv, argv[1], L"w") != 0 || !csv) return 1;
    fputs("t,frameIndex,presents,changed,dx,dy,lx,ly,lz,lw,rx,ry,rz,rw\n", csv);

    puts("Waiting for head movement (up to 3 minutes)...");
    pox::Quat prevQ{};
    double prevT = Now();
    bool started = false;
    double startT = 0, firstFrameDeadline = Now() + 180;
    std::vector<Tick> ticks;
    ticks.reserve(40000);
    std::vector<uint8_t> prevGray(kGW * kGH), gray(kGW * kGH);
    bool havePrev = false;
    pox::TanFov fov;
    int rawW = 0, rawH = 0;

    for (;;) {
        pox::SteamVrSource::Frame frame{};
        if (!vr.Next(device.Get(), ctx.Get(), 0, false, pox::MirrorPoseMode::Latest, &frame)) {
            if (!vr.Connected()) break;
            if (Now() > firstFrameDeadline && !started) break;
            Sleep(1);
            continue;
        }
        const double t = Now();
        const pox::Quat latest{frame.info.orientation[0], frame.info.orientation[1], frame.info.orientation[2], frame.info.orientation[3]};
        if (!started) {
            double yaw = 0, pitch = 0;
            CameraDelta(prevQ, latest, &yaw, &pitch);
            const double dt = std::max(1e-4, t - prevT);
            if (t - firstFrameDeadline + 180 > 0.5 && std::hypot(yaw, pitch) / dt > pox::Radians(12)) {
                started = true;
                startT = t;
                puts("Head movement seen, capturing...");
            }
            prevQ = latest;
            prevT = t;
            if (!started) {
                if (t > firstFrameDeadline) break;
                Sleep(4);
                continue;
            }
        }
        fov = {frame.info.tanLeft, frame.info.tanRight, frame.info.tanUp, frame.info.tanDown};

        vr::Compositor_FrameTiming timing{};
        timing.m_nSize = sizeof(timing);
        vr.Compositor()->GetFrameTiming(&timing, 0);
        Tick tk{};
        tk.t = t;
        tk.latest = latest;
        tk.render = timing.m_HmdPose.bPoseIsValid ? pox::SteamVrSource::QuatFromMatrix(timing.m_HmdPose.mDeviceToAbsoluteTracking) : latest;
        tk.frameIndex = timing.m_nFrameIndex;
        tk.presents = timing.m_nNumFramePresents;

        const pox::Mat3 identity = pox::ToMat3(pox::Quat{});
        warp.Render(ctx.Get(), rtv.Get(), kW, kH, frame.srv, identity, fov, fov, 1.0f, 1.0f);
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        ctx->CopyResource(staging.Get(), downscaled.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
        for (int y = 0; y < kGH; ++y) {
            const uint8_t* r0 = static_cast<uint8_t*>(m.pData) + (y * 2) * m.RowPitch;
            const uint8_t* r1 = r0 + m.RowPitch;
            for (int x = 0; x < kGW; ++x) {
                int total = 0;
                for (int k = 0; k < 2; ++k) {
                    total += r0[(x * 2 + k) * 4 + 1] + r1[(x * 2 + k) * 4 + 1];  // green channel
                }
                gray[y * kGW + x] = static_cast<uint8_t>(total / 4);
            }
        }
        ctx->Unmap(staging.Get(), 0);
        rawW = kW;
        rawH = kH;

        double diff = 0;
        if (havePrev) {
            long long sum = 0;
            for (size_t i = 0; i < gray.size(); i += 7) sum += std::abs(static_cast<int>(gray[i]) - static_cast<int>(prevGray[i]));
            diff = static_cast<double>(sum) / (gray.size() / 7);
        }
        if (!havePrev || diff > 0.02) {
            tk.changed = true;
            if (havePrev && !FindShift(prevGray, gray, &tk.dx, &tk.dy)) tk.dx = tk.dy = 0;
            prevGray = gray;
            havePrev = true;
        }
        ticks.push_back(tk);
        fprintf(csv, "%.6f,%u,%u,%d,%.3f,%.3f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n", t - startT, tk.frameIndex, tk.presents, tk.changed ? 1 : 0, tk.dx, tk.dy,
                tk.latest.x, tk.latest.y, tk.latest.z, tk.latest.w, tk.render.x, tk.render.y, tk.render.z, tk.render.w);
        if (t - startT > seconds) break;
    }
    fclose(csv);
    if (ticks.size() < 100) {
        puts("Not enough data: no head movement seen, or the mirror had no image.");
        return 1;
    }

    // Summary of update rates.
    int changes = 0, frameSteps = 0;
    for (size_t i = 0; i < ticks.size(); ++i) {
        if (ticks[i].changed) ++changes;
        if (i && ticks[i].frameIndex != ticks[i - 1].frameIndex) ++frameSteps;
    }
    const double span = ticks.back().t - ticks.front().t;
    std::wstring summaryPath = std::wstring(argv[1]) + L".summary.txt";
    FILE* out = nullptr;
    _wfopen_s(&out, summaryPath.c_str(), L"w");
    if (!out) out = stdout;
    char line[256];
    sprintf_s(line, "captured %.1f s, %zu samples (%.0f/s); image changed %.0f/s; frame index stepped %.0f/s; FOV tan L %.3f R %.3f U %.3f D %.3f; size %dx%d\n", span, ticks.size(),
              ticks.size() / span, changes / span, frameSteps / span, fov.left, fov.right, fov.up, fov.down, rawW, rawH);
    fputs(line, stdout);
    fputs(line, out);

    // Build angle series. Turning left (+yaw) slides the picture right (+dx), and looking up (+pitch)
    // slides it down (+dy), so image motion and head motion have the same sign here.
    const double radPerPixelX = (fov.right - fov.left) / kGW, radPerPixelY = (fov.up - fov.down) / kGH;
    std::vector<double> imgT, imgX, imgY;
    double sx = 0, sy = 0;
    for (const Tick& k : ticks) {
        if (!k.changed) continue;
        sx += k.dx * radPerPixelX;
        sy += k.dy * radPerPixelY;
        imgT.push_back(k.t);
        imgX.push_back(sx);
        imgY.push_back(sy);
    }
    auto series = [&](bool render, std::vector<double>& ts, std::vector<double>& yaws, std::vector<double>& pitches) {
        double y = 0, p = 0;
        for (size_t i = 0; i < ticks.size(); ++i) {
            if (i) {
                double dy = 0, dp = 0;
                CameraDelta(render ? ticks[i - 1].render : ticks[i - 1].latest, render ? ticks[i].render : ticks[i].latest, &dy, &dp);
                y += dy;
                p += dp;
            }
            ts.push_back(ticks[i].t);
            yaws.push_back(y);
            pitches.push_back(p);
        }
    };
    std::vector<double> lt, ly, lp, rt, ry, rp;
    series(false, lt, ly, lp);
    series(true, rt, ry, rp);
    double totalYaw = 0;
    for (size_t i = 1; i < ly.size(); ++i) totalYaw += std::fabs(ly[i] - ly[i - 1]);
    sprintf_s(line, "head yaw travelled %.0f deg in total\n", totalYaw * 180.0 / pox::kPi);
    fputs(line, stdout);
    fputs(line, out);
    Report("yaw latest", imgT, imgX, lt, ly, out);
    Report("pitch latest", imgT, imgY, lt, lp, out);
    Report("yaw render", imgT, imgX, rt, ry, out);
    Report("pitch render", imgT, imgY, rt, rp, out);
    if (out != stdout) fclose(out);
    vr.Shutdown();
    puts("done");
    return 0;
}
