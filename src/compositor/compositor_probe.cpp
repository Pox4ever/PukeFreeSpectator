// Logging-only probe loaded into vrcompositor.exe. It records which textures the compositor opens, binds and
// copies, and changes nothing it sees. Every hook forwards to the original function. Restarting SteamVR removes it.
//
// Device vtables live in d3d11.dll and are shared, so a throwaway device's table reaches the compositor's device.
// Context vtables are allocated per object, so each real context is patched when first seen through its device.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <share.h>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

std::wstring g_logPath;
std::recursive_mutex g_mutex;

void Log(const char* fmt, ...) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a") != 0 || !f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
}

using SetSRV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using CopyFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
using OpenFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, HANDLE, REFIID, void**);
using Open1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device1*, HANDLE, REFIID, void**);
using DeferredFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**);

using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using SetRTFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using SetCBFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using UpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);

struct Originals {
    SetSRV ps = nullptr, cs = nullptr, vs = nullptr;
    ExecuteFn execute = nullptr;
    CopyFn copy = nullptr;
    CopyRegionFn copyRegion = nullptr;
    DrawFn draw = nullptr;
    DrawIndexedFn drawIndexed = nullptr;
    SetRTFn setRT = nullptr;
    SetCBFn setCB = nullptr;
    UpdateFn update = nullptr;
    MapFn map = nullptr;
    UnmapFn unmap = nullptr;
};

// Ordered event trace: a burst is recorded in memory and written out afterwards, to keep the hooks quick.
std::string g_trace;
int g_traceLeft = 0;
uint64_t g_nextTraceMs = 0;
int g_tracesWritten = 0;
std::wstring g_tracePath;
std::map<ID3D11Resource*, void*> g_mapped;
std::map<ID3D11Resource*, std::pair<std::string, UINT>> g_bufferNames;
std::wstring g_scenePath;
FILE* g_sceneFile = nullptr;
int g_sceneRecords = 0;
std::wstring g_cbPath;
FILE* g_cbFile = nullptr;
int g_cbRecords = 0;

// Plain call counters, reported with each activity summary.
std::map<std::string, uint64_t> g_calls;
std::string BufferName(ID3D11Resource* r) {
    static const GUID kName = {0x429b8c22, 0x9188, 0x4b0c, {0x87, 0x42, 0xac, 0xb0, 0xbf, 0x85, 0xc2, 0x00}};
    char name[128] = {};
    UINT size = sizeof(name) - 1;
    if (FAILED(r->GetPrivateData(kName, &size, name))) return "(unnamed)";
    return name;
}

void Trace(const char* fmt, ...) {
    if (g_traceLeft <= 0) return;
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    char line[300];
    int n = sprintf_s(line, "%10.1f ", static_cast<double>(c.QuadPart % (f.QuadPart * 1000)) * 1e6 / static_cast<double>(f.QuadPart));
    va_list a;
    va_start(a, fmt);
    n += vsprintf_s(line + n, sizeof(line) - n, fmt, a);
    va_end(a);
    g_trace.append(line, n);
    g_trace += '\n';
    if (--g_traceLeft == 0) {
        FILE* out = nullptr;
        if (_wfopen_s(&out, g_tracePath.c_str(), L"a") == 0 && out) {
            fprintf(out, "=== trace burst %d\n", ++g_tracesWritten);
            fwrite(g_trace.data(), 1, g_trace.size(), out);
            fclose(out);
        }
        g_trace.clear();
    }
}
std::map<void**, Originals> g_tables;
OpenFn g_open = nullptr;
Open1Fn g_open1 = nullptr;
DeferredFn g_deferred = nullptr;

Originals& Orig(ID3D11DeviceContext* c) {
    return g_tables[*reinterpret_cast<void***>(c)];
}

struct Stat {
    uint64_t count = 0;
    UINT w = 0, h = 0, array = 0, format = 0, misc = 0, slot = 0;
};
std::set<ID3D11Resource*> g_opened;
std::map<std::string, Stat> g_stats;
uint64_t g_lastDumpMs = 0;
uint64_t g_execute = 0;

// Labels a texture in the log; textures opened from a game's handle are the ones that matter.
void Count(const char* what, void** table, ID3D11Resource* res, UINT slot) {
    if (!res) return;
    D3D11_RESOURCE_DIMENSION dim{};
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return;
    char key[120];
    sprintf_s(key, "%s table %p res %p%s", what, table, res, g_opened.count(res) ? " GAME" : "");
    Stat& s = g_stats[key];
    if (s.count == 0) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
        s = {0, d.Width, d.Height, d.ArraySize, static_cast<UINT>(d.Format), d.MiscFlags, slot};
    }
    ++s.count;
}

void MaybeDump() {
    const uint64_t now = GetTickCount64();
    if (now - g_lastDumpMs < 3000) return;
    g_lastDumpMs = now;
    Log("--- activity in the last report period (ExecuteCommandList calls: %llu)", g_execute);
    g_execute = 0;
    for (auto& [name, n] : g_calls) Log("calls %s = %llu", name.c_str(), n);
    g_calls.clear();
    for (auto& [k, s] : g_stats) {
        const bool game = k.find("GAME") != std::string::npos;
        if (!game && s.count < 20) continue;
        Log("%s %ux%u array %u format %u misc 0x%x slot %u count %llu", k.c_str(), s.w, s.h, s.array, s.format, s.misc, s.slot, s.count);
    }
    g_stats.clear();
}

void NoteViews(const char* what, ID3D11DeviceContext* c, ID3D11ShaderResourceView* const* views, UINT count, UINT start) {
    if (!views) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (UINT i = 0; i < count; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> res;
        views[i]->GetResource(&res);
        Count(what, *reinterpret_cast<void***>(c), res.Get(), start + i);
        const bool game = g_opened.count(res.Get()) != 0;
        if (game && g_traceLeft == 0 && g_tracesWritten < 6 && GetTickCount64() >= g_nextTraceMs) {
            g_traceLeft = 500;  // start a burst the moment a game texture is bound
            g_nextTraceMs = GetTickCount64() + 4000;
        }
        if (g_traceLeft > 0) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            views[i]->GetDesc(&sd);
            Trace("%s-SRV slot %u res %p%s viewFmt %u", what, start + i, res.Get(), game ? " GAME" : "", sd.Format);
        }
    }
    MaybeDump();
}

void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* c, UINT n, UINT s) {
    DrawFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        Trace("DRAW verts %u start %u", n, s);
        ++g_calls["Draw"];
        MaybeDump();
        f = Orig(c).draw;
    }
    f(c, n, s);
}
void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b) {
    DrawIndexedFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        Trace("DRAWINDEXED idx %u start %u", n, s);
        ++g_calls["DrawIndexed"];
        MaybeDump();
        f = Orig(c).drawIndexed;
    }
    f(c, n, s, b);
}
void STDMETHODCALLTYPE HookSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    SetRTFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (g_traceLeft > 0 && n > 0 && rtv && rtv[0]) {
            ComPtr<ID3D11Resource> res;
            rtv[0]->GetResource(&res);
            ComPtr<ID3D11Texture2D> tex;
            D3D11_TEXTURE2D_DESC d{};
            if (SUCCEEDED(res.As(&tex))) tex->GetDesc(&d);
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rtv[0]->GetDesc(&rd);
            Trace("RT res %p %ux%u array %u fmt %u slice %u misc 0x%x", res.Get(), d.Width, d.Height, d.ArraySize, d.Format, rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? rd.Texture2DArray.FirstArraySlice : 0, d.MiscFlags);
        }
        f = Orig(c).setRT;
    }
    f(c, n, rtv, dsv);
}
void STDMETHODCALLTYPE HookSetCB(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) {
    SetCBFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        for (UINT i = 0; i < n && b && g_traceLeft > 0; ++i) {
            if (b[i]) Trace("PS-CB slot %u buf %p", s + i, b[i]);
        }
        f = Orig(c).setCB;
    }
    f(c, s, n, b);
}
void STDMETHODCALLTYPE HookUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp, UINT dp) {
    UpdateFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        {
            D3D11_RESOURCE_DIMENSION kind{};
            r->GetType(&kind);
            char key[180];
            if (kind == D3D11_RESOURCE_DIMENSION_BUFFER) {
                D3D11_BUFFER_DESC bd{};
                static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
                const std::string name = BufferName(r);
                sprintf_s(key, "Update buffer '%s' size %u", name.c_str(), bd.ByteWidth);
                // The scene index, if this is how it gets there.
                if (name.find("SceneTextureIndex") != std::string::npos && src && g_sceneRecords < 40) {
                    Log("scene index update: first word %u", *static_cast<const uint32_t*>(src));
                    ++g_sceneRecords;
                }
            } else {
                sprintf_s(key, "Update non-buffer dim %d", static_cast<int>(kind));
            }
            ++g_calls[key];
        }
        if (g_traceLeft > 0 && src) {
            D3D11_RESOURCE_DIMENSION dim{};
            r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
                const auto* v = static_cast<const uint32_t*>(src);
                D3D11_BUFFER_DESC bd{};
                static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
                Trace("UPDATE buf %p size %u first4 %u %u %u %u", r, bd.ByteWidth, bd.ByteWidth >= 4 ? v[0] : 0, bd.ByteWidth >= 8 ? v[1] : 0, bd.ByteWidth >= 12 ? v[2] : 0, bd.ByteWidth >= 16 ? v[3] : 0);
            }
        }
        f = Orig(c).update;
    }
    f(c, r, sub, box, src, rp, dp);
}
HRESULT STDMETHODCALLTYPE HookMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* m) {
    MapFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        f = Orig(c).map;
        D3D11_RESOURCE_DIMENSION kind{};
        r->GetType(&kind);
        char key[180];
        if (kind == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC bd{};
            static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
            sprintf_s(key, "Map type %d buffer '%s' size %u", static_cast<int>(type), BufferName(r).c_str(), bd.ByteWidth);
        } else {
            sprintf_s(key, "Map type %d non-buffer dim %d", static_cast<int>(type), static_cast<int>(kind));
        }
        ++g_calls[key];
    }
    const HRESULT hr = f(c, r, sub, type, flags, m);
    if (SUCCEEDED(hr) && m && type == D3D11_MAP_READ) {
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER || dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            auto it = g_bufferNames.find(r);
            if (it == g_bufferNames.end()) {
                const std::string name = BufferName(r);
                UINT bytes = 0;
                if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
                    D3D11_BUFFER_DESC bd{};
                    static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
                    bytes = bd.ByteWidth;
                    Log("read-mapped buffer %p named '%s' size %u", r, name.c_str(), bytes);
                } else {
                    D3D11_TEXTURE2D_DESC td{};
                    static_cast<ID3D11Texture2D*>(r)->GetDesc(&td);
                    bytes = m->RowPitch * td.Height;
                    Log("read-mapped texture %p named '%s' %ux%u format %u rowpitch %u", r, name.c_str(), td.Width, td.Height, td.Format, m->RowPitch);
                }
                it = g_bufferNames.emplace(r, std::make_pair(name, bytes)).first;
            }
            if (it->second.second > 0 && it->second.second <= 16384 && m->pData) {
                if (!g_sceneFile && g_sceneRecords < 3500) g_sceneFile = _wfsopen(g_scenePath.c_str(), L"wb", _SH_DENYNO);
                if (g_sceneFile && g_sceneRecords >= 3500) {
                    fclose(g_sceneFile);
                    g_sceneFile = nullptr;
                }
                if (g_sceneFile) {
                    const uint64_t tick = GetTickCount64();
                    const uint32_t bytes = it->second.second;
                    fwrite(&tick, 8, 1, g_sceneFile);
                    fwrite(&bytes, 4, 1, g_sceneFile);
                    fwrite(m->pData, 1, bytes, g_sceneFile);
                    fflush(g_sceneFile);
                    ++g_sceneRecords;
                }
            }
        }
    }
    if (SUCCEEDED(hr) && m && type != D3D11_MAP_READ) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        g_mapped[r] = m->pData;
    }
    return hr;
}
void STDMETHODCALLTYPE HookUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    UnmapFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        auto it = g_mapped.find(r);
        if (it != g_mapped.end()) {
            D3D11_RESOURCE_DIMENSION dim{};
            r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER && it->second) {
                D3D11_BUFFER_DESC bd{};
                static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
                const auto* v = static_cast<const uint32_t*>(it->second);
                // Record the small per-draw constant buffers, which may hold the image index and warp data.
                if (bd.ByteWidth == 400) {
                    if (!g_cbFile && g_cbRecords < 12000) g_cbFile = _wfsopen(g_cbPath.c_str(), L"wb", _SH_DENYNO);
                    if (g_cbFile) {
                        const uint64_t tick = GetTickCount64();
                        const uint64_t id = reinterpret_cast<uint64_t>(r);
                        fwrite(&tick, 8, 1, g_cbFile);
                        fwrite(&id, 8, 1, g_cbFile);
                        fwrite(it->second, 1, 400, g_cbFile);
                        if (++g_cbRecords >= 12000) {
                            fclose(g_cbFile);
                            g_cbFile = nullptr;
                        }
                    }
                }
                if (bd.ByteWidth <= 64) Trace("MAPPED buf %p size %u first4 %u %u %u %u", r, bd.ByteWidth, bd.ByteWidth >= 4 ? v[0] : 0, bd.ByteWidth >= 8 ? v[1] : 0, bd.ByteWidth >= 12 ? v[2] : 0, bd.ByteWidth >= 16 ? v[3] : 0);
            }
            g_mapped.erase(it);
        }
        f = Orig(c).unmap;
    }
    f(c, r, sub);
}

void STDMETHODCALLTYPE HookPS(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    NoteViews("PS", c, v, n, s);
    SetSRV f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        f = Orig(c).ps;
    }
    f(c, s, n, v);
}
void STDMETHODCALLTYPE HookCS(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    NoteViews("CS", c, v, n, s);
    SetSRV f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        f = Orig(c).cs;
    }
    f(c, s, n, v);
}
void STDMETHODCALLTYPE HookVS(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    NoteViews("VS", c, v, n, s);
    SetSRV f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        f = Orig(c).vs;
    }
    f(c, s, n, v);
}
void STDMETHODCALLTYPE HookExecute(ID3D11DeviceContext* c, ID3D11CommandList* l, BOOL r) {
    ExecuteFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ++g_execute;
        f = Orig(c).execute;
    }
    f(c, l, r);
}
void STDMETHODCALLTYPE HookCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    CopyFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        Count("COPY-FROM", *reinterpret_cast<void***>(c), src, 0);
        MaybeDump();
        f = Orig(c).copy;
    }
    f(c, dst, src);
}
void STDMETHODCALLTYPE HookCopyRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT ss, const D3D11_BOX* box) {
    CopyRegionFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        Count("COPYREGION-FROM", *reinterpret_cast<void***>(c), src, ss);
        MaybeDump();
        f = Orig(c).copyRegion;
    }
    f(c, dst, ds, x, y, z, src, ss, box);
}

// Counts for draw and compute variants, which forward by table lookup.
using Draw5Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using Draw4Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using Update1Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
std::map<void**, Draw5Fn> g_drawIndexedInst;
std::map<void**, Draw4Fn> g_drawInst;
std::map<void**, DispatchFn> g_dispatch;
std::map<void**, Update1Fn> g_update1;

void STDMETHODCALLTYPE HookDrawIndexedInst(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT g) {
    Draw5Fn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ++g_calls["DrawIndexedInstanced"];
        MaybeDump();
        f = g_drawIndexedInst[*reinterpret_cast<void***>(c)];
    }
    f(c, a, b, d, e, g);
}
void STDMETHODCALLTYPE HookDrawInst(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    Draw4Fn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ++g_calls["DrawInstanced"];
        MaybeDump();
        f = g_drawInst[*reinterpret_cast<void***>(c)];
    }
    f(c, a, b, d, e);
}
void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext* c, UINT a, UINT b, UINT d) {
    DispatchFn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        ++g_calls["Dispatch"];
        MaybeDump();
        f = g_dispatch[*reinterpret_cast<void***>(c)];
    }
    f(c, a, b, d);
}
void STDMETHODCALLTYPE HookUpdate1(ID3D11DeviceContext1* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp, UINT dp, UINT flags) {
    Update1Fn f;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        char key[180];
        D3D11_RESOURCE_DIMENSION kind{};
        r->GetType(&kind);
        if (kind == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC bd{};
            static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
            const std::string name = BufferName(r);
            sprintf_s(key, "Update1 buffer '%s' size %u", name.c_str(), bd.ByteWidth);
            if (name.find("SceneTextureIndex") != std::string::npos && src && g_sceneRecords < 40) {
                Log("scene index update1: first word %u", *static_cast<const uint32_t*>(src));
                ++g_sceneRecords;
            }
        } else {
            sprintf_s(key, "Update1 non-buffer dim %d", static_cast<int>(kind));
        }
        ++g_calls[key];
        f = g_update1[*reinterpret_cast<void***>(c)];
    }
    f(c, r, sub, box, src, rp, dp, flags);
}

template <typename T>
bool Patch(void** vtable, int index, void* hook, T* original) {
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *original = reinterpret_cast<T>(vtable[index]);
    InterlockedExchangePointer(&vtable[index], hook);
    DWORD ignored = 0;
    VirtualProtect(&vtable[index], sizeof(void*), old, &ignored);
    return true;
}

// Patches one context's function table, once.
void PatchContext(ID3D11DeviceContext* ctx, const char* kind) {
    if (!ctx) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    void** table = *reinterpret_cast<void***>(ctx);
    if (g_tables.count(table)) return;
    Originals o;
    const bool ok = Patch(table, 8, reinterpret_cast<void*>(HookPS), &o.ps) && Patch(table, 67, reinterpret_cast<void*>(HookCS), &o.cs) &&
                    Patch(table, 25, reinterpret_cast<void*>(HookVS), &o.vs) && Patch(table, 58, reinterpret_cast<void*>(HookExecute), &o.execute) &&
                    Patch(table, 47, reinterpret_cast<void*>(HookCopy), &o.copy) && Patch(table, 46, reinterpret_cast<void*>(HookCopyRegion), &o.copyRegion) &&
                    Patch(table, 13, reinterpret_cast<void*>(HookDraw), &o.draw) && Patch(table, 12, reinterpret_cast<void*>(HookDrawIndexed), &o.drawIndexed) &&
                    Patch(table, 33, reinterpret_cast<void*>(HookSetRT), &o.setRT) && Patch(table, 16, reinterpret_cast<void*>(HookSetCB), &o.setCB) &&
                    Patch(table, 48, reinterpret_cast<void*>(HookUpdate), &o.update) && Patch(table, 14, reinterpret_cast<void*>(HookMap), &o.map) &&
                    Patch(table, 15, reinterpret_cast<void*>(HookUnmap), &o.unmap);
    Draw5Fn dii = nullptr;
    Draw4Fn di = nullptr;
    DispatchFn dis = nullptr;
    Update1Fn up1 = nullptr;
    Patch(table, 20, reinterpret_cast<void*>(HookDrawIndexedInst), &dii);
    Patch(table, 21, reinterpret_cast<void*>(HookDrawInst), &di);
    Patch(table, 41, reinterpret_cast<void*>(HookDispatch), &dis);
    Patch(table, 116, reinterpret_cast<void*>(HookUpdate1), &up1);
    g_drawIndexedInst[table] = dii;
    g_drawInst[table] = di;
    g_dispatch[table] = dis;
    g_update1[table] = up1;
    g_tables[table] = o;
    Log("patched %s context %p table %p: %d", kind, ctx, table, ok ? 1 : 0);
}

void NoteOpened(ID3D11Device* dev, HANDLE h, void** out, HRESULT hr, const char* how) {
    ComPtr<ID3D11DeviceContext> immediate;
    dev->GetImmediateContext(&immediate);
    PatchContext(immediate.Get(), "immediate");
    if (FAILED(hr) || !out || !*out) return;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&tex)))) return;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    ComPtr<ID3D11Resource> res;
    tex.As(&res);
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        g_opened.insert(res.Get());
    }
    Log("%s handle %p -> res %p %ux%u array %u samples %u format %u bind 0x%x misc 0x%x", how, h, res.Get(), d.Width, d.Height, d.ArraySize, d.SampleDesc.Count, d.Format, d.BindFlags, d.MiscFlags);
}
HRESULT STDMETHODCALLTYPE HookOpen(ID3D11Device* dev, HANDLE h, REFIID iid, void** out) {
    const HRESULT hr = g_open(dev, h, iid, out);
    NoteOpened(dev, h, out, hr, "OpenSharedResource");
    return hr;
}
HRESULT STDMETHODCALLTYPE HookOpen1(ID3D11Device1* dev, HANDLE h, REFIID iid, void** out) {
    const HRESULT hr = g_open1(dev, h, iid, out);
    NoteOpened(dev, h, out, hr, "OpenSharedResource1");
    return hr;
}
HRESULT STDMETHODCALLTYPE HookDeferred(ID3D11Device* dev, UINT flags, ID3D11DeviceContext** out) {
    const HRESULT hr = g_deferred(dev, flags, out);
    if (SUCCEEDED(hr) && out && *out) PatchContext(*out, "new deferred");
    return hr;
}

DWORD WINAPI Install(void*) {
    ComPtr<ID3D11Device> dev;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &level, nullptr))) {
        Log("could not create a device");
        return 1;
    }
    void** table = *reinterpret_cast<void***>(dev.Get());
    const bool ok = Patch(table, 28, reinterpret_cast<void*>(HookOpen), &g_open) && Patch(table, 48, reinterpret_cast<void*>(HookOpen1), &g_open1) &&
                    Patch(table, 27, reinterpret_cast<void*>(HookDeferred), &g_deferred);
    Log("probe loaded in pid %lu; feature level 0x%x; device table %p; device hooks installed: %d", GetCurrentProcessId(), level, table, ok ? 1 : 0);
    return ok ? 0 : 1;
}

}  // namespace

BOOL WINAPI DllMain(HMODULE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(module, path, MAX_PATH);
        g_logPath = path;
        const std::wstring dir = g_logPath.substr(0, g_logPath.find_last_of(L"\\/"));
        g_logPath = dir + L"\\compositor_probe2.log";
        g_tracePath = dir + L"\\compositor_trace.log";
        g_scenePath = dir + L"\\compositor_scene3.bin";
        g_cbPath = dir + L"\\compositor_cb.bin";
        HANDLE t = CreateThread(nullptr, 0, Install, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
