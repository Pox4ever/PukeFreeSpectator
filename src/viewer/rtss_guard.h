// Keeps RivaTuner Statistics Server's (RTSS, installed with MSI Afterburner) patch out of this process.
//
// RTSS loads RTSSHooks64.dll into every program and overwrites the first bytes of DXGI's Present, Present1 and
// ResizeBuffers with a jump. OBS Game Capture patches the same functions, and with RTSS's jump in place its capture
// either never starts or delivers one frame and then freezes. This window has nothing for RTSS to draw on anyway.
//
// Tick() puts DXGI's original bytes back, read from the dxgi.dll file, but only where the jump leads into
// RTSSHooks64.dll, so OBS's own patch stays. It has to start before OBS can attach: OBS's patch goes on top of whatever
// it finds, and removing RTSS's jump afterwards would remove OBS's with it. RTSS reapplies its patch at least once
// after loading, so Tick() keeps checking.
//
// If RTSS changes how it patches, Tick() simply stops matching and Game Capture would freeze again. In that case set
// RTSS's "Application detection level" to None for pox_viewer.exe.
#pragma once
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <vector>

#pragma comment(lib, "psapi.lib")

namespace pox {

class RtssGuard {
public:
    // Finds DXGI's functions by making a throwaway swap chain on a hidden window, so this works before the viewer has a
    // real one. Call first thing at startup.
    void Init() {
        HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window) return;
        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.OutputWindow = window;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Microsoft::WRL::ComPtr<IDXGISwapChain> swap;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc, &swap, &device, nullptr, nullptr))) Watch(swap.Get());
        swap.Reset();
        device.Reset();
        DestroyWindow(window);
        Tick();
    }

    // Records this swap chain's functions, if they aren't known yet.
    void Watch(IDXGISwapChain* swap) {
        const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
        MODULEINFO module{};
        if (!swap || !dxgi || !GetModuleInformation(GetCurrentProcess(), dxgi, &module, sizeof(module))) return;
        const std::vector<unsigned char> file = ReadModuleFile(dxgi);
        void** table = *reinterpret_cast<void***>(swap);
        constexpr int kPresent = 8, kResizeBuffers = 13, kPresent1 = 22;
        Add(table[kPresent], module, file);
        Add(table[kResizeBuffers], module, file);
        // Only IDXGISwapChain1's table is sure to reach Present1.
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swap1;
        if (SUCCEEDED(swap->QueryInterface(IID_PPV_ARGS(&swap1)))) Add((*reinterpret_cast<void***>(swap1.Get()))[kPresent1], module, file);
    }

    void Tick() {
        const HMODULE rtss = GetModuleHandleW(L"RTSSHooks64.dll");
        MODULEINFO module{};
        if (!rtss || !GetModuleInformation(GetCurrentProcess(), rtss, &module, sizeof(module))) return;
        const auto start = reinterpret_cast<uintptr_t>(module.lpBaseOfDll);
        const uintptr_t end = start + module.SizeOfImage;
        for (const Target& t : targets_) {
            if (t.entry[0] != kJump) continue;
            const uintptr_t destination = FollowJumps(t.entry);
            if (destination < start || destination >= end) continue;
            DWORD old = 0;
            if (!VirtualProtect(t.entry, kPatchSize, PAGE_EXECUTE_READWRITE, &old)) continue;
            std::memcpy(t.entry, t.original, kPatchSize);
            VirtualProtect(t.entry, kPatchSize, old, &old);
            FlushInstructionCache(GetCurrentProcess(), t.entry, kPatchSize);
            ++removed_;
        }
    }

    int removed() const { return removed_; }

private:
    static constexpr unsigned char kJump = 0xE9;
    static constexpr size_t kPatchSize = 5;
    static constexpr size_t kCheckSize = 14;  // bytes compared with the file, to be sure both are the same version

    struct Target {
        unsigned char* entry;
        unsigned char original[kPatchSize];
    };

    void Add(void* function, const MODULEINFO& module, const std::vector<unsigned char>& file) {
        auto* entry = static_cast<unsigned char*>(function);
        const auto base = reinterpret_cast<uintptr_t>(module.lpBaseOfDll);
        const auto address = reinterpret_cast<uintptr_t>(entry);
        if (address < base || address + kCheckSize > base + module.SizeOfImage) return;  // not in dxgi.dll: leave it alone
        for (const Target& t : targets_)
            if (t.entry == entry) return;
        const unsigned char* original = FileBytesAt(file, static_cast<uint32_t>(address - base));
        if (!original) return;
        // A patch only covers the first bytes, so what follows must already match the file.
        if (std::memcmp(entry + kPatchSize, original + kPatchSize, kCheckSize - kPatchSize) != 0) return;
        Target t{entry, {}};
        std::memcpy(t.original, original, kPatchSize);
        targets_.push_back(t);
    }

    // Where a chain of jumps ends. Returns 0 if it runs into memory that can't be read.
    static uintptr_t FollowJumps(unsigned char* at) {
        for (int i = 0; i < 4; ++i) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
            if (at[0] == kJump) {
                at = at + 5 + *reinterpret_cast<int32_t*>(at + 1);
            } else if (at[0] == 0xFF && at[1] == 0x25) {  // jmp [rip + offset]
                auto* slot = reinterpret_cast<uintptr_t*>(at + 6 + *reinterpret_cast<int32_t*>(at + 2));
                if (!VirtualQuery(slot, &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
                at = reinterpret_cast<unsigned char*>(*slot);
            } else {
                break;
            }
        }
        return reinterpret_cast<uintptr_t>(at);
    }

    static std::vector<unsigned char> ReadModuleFile(HMODULE module) {
        wchar_t path[MAX_PATH] = {};
        std::vector<unsigned char> bytes;
        if (!GetModuleFileNameW(module, path, MAX_PATH)) return bytes;
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return bytes;
        LARGE_INTEGER size{};
        DWORD got = 0;
        if (GetFileSizeEx(file, &size) && size.QuadPart < (64LL << 20)) {
            bytes.resize(static_cast<size_t>(size.QuadPart));
            if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) || got != bytes.size()) bytes.clear();
        }
        CloseHandle(file);
        return bytes;
    }

    // The file's bytes for a loaded address, or nullptr.
    static const unsigned char* FileBytesAt(const std::vector<unsigned char>& file, uint32_t rva) {
        if (file.size() < sizeof(IMAGE_DOS_HEADER)) return nullptr;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.size()) return nullptr;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        const auto* tableEnd = reinterpret_cast<const unsigned char*>(section + nt->FileHeader.NumberOfSections);
        if (tableEnd > file.data() + file.size()) return nullptr;
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
            if (rva < section->VirtualAddress || rva >= section->VirtualAddress + section->SizeOfRawData) continue;
            const size_t offset = static_cast<size_t>(section->PointerToRawData) + (rva - section->VirtualAddress);
            return offset + kCheckSize <= file.size() ? file.data() + offset : nullptr;
        }
        return nullptr;
    }

    std::vector<Target> targets_;
    int removed_ = 0;
};

}  // namespace pox
