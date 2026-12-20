// Command-line loader, mostly for testing; the viewer normally does this itself.
// Usage: pox_inject <full path to dll>
#include <cstdio>

#include "load_into_compositor.h"

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        puts("usage: pox_inject <full path to dll>");
        return 2;
    }
    const DWORD pid = pox::FindCompositorProcess();
    if (!pid) {
        puts("vrcompositor.exe is not running. Start SteamVR first.");
        return 1;
    }
    const bool ok = pox::LoadIntoProcess(pid, argv[1]);
    printf("loaded into vrcompositor pid %lu: %s\n", pid, ok ? "yes" : "NO");
    return ok ? 0 : 1;
}
