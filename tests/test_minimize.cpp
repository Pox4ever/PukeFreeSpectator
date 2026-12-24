// Minimizes a real viewer and checks that a screen recorder still gets a moving picture: it looks through
// Windows.Graphics.Capture, which is what OBS's Window Capture uses. A viewer window shows for about 20 seconds. It runs
// under its own names and settings, so a running game and your own viewer aren't touched. Run build.cmd first.
//
//   build\test_minimize.exe [viewer exe, default pox_viewer.exe beside this one]
#include "viewer_window.h"

namespace {

Recorder::Result g_normal;
void CheckPicture(Recorder& recorder, const char* when) {
    const Recorder::Result r = recorder.Watch(1500);
    printf("%s: %d frames, %d new pictures, %d black, %dx%d\n", when, r.frames, r.changed, r.black, r.width, r.height);
    Check(r.frames > 0 && r.black == 0, "never black");
    Check(r.changed >= 20 && (!g_normal.frames || r.changed * 2 >= g_normal.changed), "keeps moving");
    if (g_normal.frames) Check(r.width == g_normal.width && r.height == g_normal.height, "same size");
}

bool OutOfSight(HWND h) { return !IsIconic(h) && IsWindowVisible(h) && !MonitorFromWindow(h, MONITOR_DEFAULTTONULL); }

bool ControlsShown(DWORD pid) {
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, L"PoxVrControls", nullptr)) != nullptr;) {
        DWORD owner = 0;
        GetWindowThreadProcessId(h, &owner);
        if (owner == pid) return IsWindowVisible(h) && !IsIconic(h);
    }
    return false;
}

// Brings the viewer to the front, as its taskbar button does. Windows may refuse that to a program in the background; then
// the viewer is told the same thing directly.
void BringBack(HWND h) {
    SetForegroundWindow(h);
    Sleep(300);
    if (OutOfSight(h)) {
        puts("  (Windows refused the switch, so sending the message it would send)");
        SendMessageW(h, WM_ACTIVATE, WA_ACTIVE, 0);
    }
    Sleep(300);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    winrt::init_apartment();
    wchar_t self[MAX_PATH] = {}, temp[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring dir = std::wstring(self).substr(0, std::wstring(self).find_last_of(L'\\') + 1);
    const std::wstring viewer = argc > 1 ? argv[1] : dir + L"pox_viewer.exe";
    GetTempPathW(MAX_PATH, temp);
    const std::wstring settings = std::wstring(temp) + L"pox_minimize_test";
    CreateDirectoryW(settings.c_str(), nullptr);
    WritePrivateProfileStringW(L"viewer", L"outputSize", L"0", (settings + L"\\viewer.ini").c_str());
    SetEnvironmentVariableW(L"POX_VIEWER_TEST_DIR", settings.c_str());
    SetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", L".minimizetest");

    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    DWORD gamePid = 0, viewerPid = 0;
    const HANDLE game = Start(job, L"\"" + dir + L"fake_game.exe\" \"" + dir + L"pox_layer.dll\" 40", &gamePid);
    const HANDLE shown = Start(job, L"\"" + viewer + L"\"", &viewerPid);
    if (!game || !shown) {
        puts("could not start the fake game and the viewer");
        return 1;
    }
    HWND h = nullptr;
    for (int i = 0; i < 100 && !(h = ViewerWindow(viewerPid)); ++i) Sleep(50);
    if (!h) {
        puts("no viewer window");
        return 1;
    }
    Sleep(2000);
    Recorder recorder;
    if (!recorder.Start(h)) {
        puts("could not record the window");
        return 1;
    }
    Sleep(500);
    RECT before{}, after{};
    GetWindowRect(h, &before);
    CheckPicture(recorder, "window open");
    g_normal = recorder.Watch(1500);

    PostMessageW(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    Sleep(500);
    CheckPicture(recorder, "after its minimize button");
    Check(OutOfSight(h), "out of sight");
    Check(ControlsShown(viewerPid), "the controls stay");
    Check(GetForegroundWindow() != h, "not in front any more");
    BringBack(h);
    GetWindowRect(h, &after);
    Check(EqualRect(&before, &after), "back where it was");

    ShowWindowAsync(h, SW_MINIMIZE);
    Sleep(700);
    CheckPicture(recorder, "after another program minimized it");
    Check(OutOfSight(h), "out of sight");
    ShowWindowAsync(h, SW_MINIMIZE);  // and again, while it's out of sight
    Sleep(700);
    CheckPicture(recorder, "minimized twice");
    Check(OutOfSight(h), "out of sight");
    BringBack(h);
    GetWindowRect(h, &after);
    Check(EqualRect(&before, &after), "back where it was");
    CheckPicture(recorder, "window open again");

    recorder.Stop();
    PostMessageW(h, WM_CLOSE, 0, 0);
    Check(WaitForSingleObject(shown, 8000) == WAIT_OBJECT_0, "viewer closes");

    // 1080p on a screen that's too small for it: smaller while it's shown, all of it out of sight.
    WritePrivateProfileStringW(L"viewer", L"outputSize", L"2", (settings + L"\\viewer.ini").c_str());
    SetEnvironmentVariableW(L"POX_VIEWER_TEST_SCREEN_HEIGHT", L"900");
    const HANDLE second = Start(job, L"\"" + viewer + L"\"", &viewerPid);
    h = nullptr;
    for (int i = 0; second && i < 100 && !(h = ViewerWindow(viewerPid)); ++i) Sleep(50);
    Sleep(1500);
    Recorder other;
    if (!h || !other.Start(h)) {
        puts("could not record the second viewer");
        return 1;
    }
    Sleep(500);
    const Recorder::Result fits = other.Watch(1000);
    PostMessageW(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    Sleep(500);
    const Recorder::Result whole = other.Watch(1500);
    printf("1080p on a small screen: %dx%d shown, %dx%d out of sight, %d new pictures, %d black\n", fits.width, fits.height, whole.width, whole.height, whole.changed, whole.black);
    Check(fits.height > 700 && fits.height <= 900, "fits on the screen");
    Check(OutOfSight(h) && whole.width >= 1920 && whole.width < 1960 && whole.height >= 1080 && whole.height < 1160, "all of it out of sight");
    Check(whole.changed >= 20 && !whole.black, "and a moving picture");
    BringBack(h);
    const Recorder::Result again = other.Watch(500);
    Check(again.width == fits.width && again.height == fits.height, "as before when it's back");
    other.Stop();
    PostMessageW(h, WM_CLOSE, 0, 0);
    Check(WaitForSingleObject(second, 8000) == WAIT_OBJECT_0, "viewer closes");
    CloseHandle(job);  // ends the fake game
    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
