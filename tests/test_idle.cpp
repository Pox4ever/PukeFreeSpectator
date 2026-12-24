// What the window shows while no game is running: nothing, black, or the player's picture or GIF. First how pictures are read,
// then a real viewer, looked at the way OBS does. Viewer windows show for about 40 seconds. It runs under its own names and
// settings, so a running game and your own viewer aren't touched. Run build.cmd first.
//
//   build\test_idle.exe [viewer exe, default pox_viewer.exe beside this one]
#include "viewer_window.h"

#include "../src/viewer/idle_picture.h"

#include <array>
#include <cmath>
#include <fstream>

namespace {

using Bytes = std::vector<uint8_t>;
std::wstring g_dir;  // for pictures and settings

void Write(const std::wstring& name, const Bytes& bytes) {
    std::ofstream f((g_dir + name).c_str(), std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// 24 bits a pixel: the left half red, the right half green.
Bytes RedGreenBmp(int w, int h) {
    const int row = (w * 3 + 3) / 4 * 4;
    BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + row * h), 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
    BITMAPINFOHEADER info{sizeof(info), w, h, 1, 24};
    Bytes out(file.bfSize);
    memcpy(&out[0], &file, sizeof(file));
    memcpy(&out[sizeof(file)], &info, sizeof(info));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) out[file.bfOffBits + y * row + x * 3 + (x < w / 2 ? 2 : 1)] = 255;
    return out;
}

// A GIF, frame by frame. Its pixels are stored without compressing them, which the format allows: a "start over" code often
// enough that the codes never grow.
enum Colour : uint8_t { kNone, kRed, kGreen, kBlue };
struct GifFrame {
    int x, y, w, h;
    Colour colour;
    int hundredths, disposal;
    bool hole = false;  // the left half of it is transparent
};
Bytes Gif(int w, int h, const std::vector<GifFrame>& frames) {
    Bytes out{'G', 'I', 'F', '8', '9', 'a'};
    const auto word = [&](int v) { out.push_back(static_cast<uint8_t>(v)), out.push_back(static_cast<uint8_t>(v >> 8)); };
    word(w), word(h);
    out.insert(out.end(), {0xF6, 0, 0});  // 128 colours
    for (int i = 0; i < 128; ++i) out.insert(out.end(), {uint8_t(i == kRed ? 255 : 0), uint8_t(i == kGreen ? 255 : 0), uint8_t(i == kBlue ? 255 : 0)});
    for (const GifFrame& f : frames) {
        out.insert(out.end(), {0x21, 0xF9, 4, static_cast<uint8_t>(f.disposal << 2 | 1)});
        word(f.hundredths);
        out.insert(out.end(), {kNone, 0, 0x2C});
        word(f.x), word(f.y), word(f.w), word(f.h);
        out.insert(out.end(), {0, 7});
        Bytes codes;
        for (int i = 0; i < f.w * f.h; ++i) {
            if (i % 100 == 0) codes.push_back(128);  // start over
            codes.push_back(f.hole && i % f.w < f.w / 2 ? kNone : f.colour);
        }
        codes.push_back(129);  // the end
        for (size_t at = 0; at < codes.size(); at += 255) {
            const size_t n = std::min<size_t>(255, codes.size() - at);
            out.push_back(static_cast<uint8_t>(n));
            out.insert(out.end(), codes.begin() + at, codes.begin() + at + n);
        }
        out.push_back(0);
    }
    out.push_back(0x3B);
    return out;
}

// The red and green picture as a photo from a phone held upright: stored lying down, with a note to turn it.
bool WriteTurnedJpeg(const std::wstring& name) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IWICMetadataQueryWriter> about;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> source;
    PROPVARIANT turn{};
    turn.vt = VT_UI2;
    turn.uiVal = 6;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
           SUCCEEDED(wic->CreateDecoderFromFilename((g_dir + L"wide.bmp").c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
           SUCCEEDED(decoder->GetFrame(0, &source)) && SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename((g_dir + name).c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) && SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->GetMetadataQueryWriter(&about)) &&
           SUCCEEDED(about->SetMetadataByName(L"/app1/ifd/{ushort=274}", &turn)) && SUCCEEDED(frame->WriteSource(source.Get(), nullptr)) && SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(encoder->Commit());
}

Colour ColourOf(int r, int g, int b) {
    if (r > 200 && g < 60 && b < 60) return kRed;
    if (g > 200 && r < 60 && b < 60) return kGreen;
    if (b > 200 && r < 60 && g < 60) return kBlue;
    return kNone;
}
// The colour at a point of the picture, or kNone where there's nothing.
Colour At(const pox::PictureFile& p, UINT x, UINT y) {
    const uint8_t* c = &p.pixels()[(size_t{y} * p.width() + x) * 4];
    return c[3] < 128 ? kNone : ColourOf(c[0], c[1], c[2]);
}

void TestReading() {
    puts("reading pictures");
    pox::PictureFile p;
    Write(L"wide.bmp", RedGreenBmp(200, 60));
    Check(p.Open(g_dir + L"wide.bmp") && p.width() == 200 && p.height() == 60 && !p.Moves(), "a plain image");
    Check(At(p, 10, 30) == kRed && At(p, 190, 30) == kGreen, "its colours, left and right");
    Check(DeleteFileW((g_dir + L"wide.bmp").c_str()) != FALSE, "the file isn't held on to");
    Write(L"wide.bmp", RedGreenBmp(200, 60));
    Check(WriteTurnedJpeg(L"phone.jpg") && p.Open(g_dir + L"phone.jpg") && p.width() == 60 && p.height() == 200, "a photo is turned upright");
    Check(p.width() == 60 && At(p, 30, 10) == kRed && At(p, 30, 190) == kGreen, "the right way round");
    Write(L"huge.bmp", RedGreenBmp(6000, 300));
    Check(p.Open(g_dir + L"huge.bmp") && p.width() == 4096 && p.height() == 205 && At(p, 100, 100) == kRed && At(p, 4000, 100) == kGreen, "a huge one is made smaller");
    DeleteFileW((g_dir + L"huge.bmp").c_str());

    // Each frame is only a part, and says what becomes of it.
    const Bytes gif = Gif(64, 36, {{0, 0, 64, 36, kRed, 20, 1}, {0, 0, 32, 36, kBlue, 0, 3}, {32, 0, 32, 36, kGreen, 7, 2, true}, {0, 0, 4, 4, kBlue, 5, 1}});
    Write(L"parts.gif", gif);
    Check(p.Open(g_dir + L"parts.gif") && p.Moves() && p.width() == 64 && p.height() == 36, "a GIF");
    for (int round = 0; round < 2; ++round) {
        Check(At(p, 10, 10) == kRed && At(p, 60, 10) == kRed && p.DelayMs() == 200, round ? "starts over from nothing" : "frame 1 fills it");
        Check(p.Next() && At(p, 10, 10) == kBlue && At(p, 60, 10) == kRed && p.DelayMs() == 100, "frame 2 covers the left; no time given is 0.1 s");
        Check(p.Next() && At(p, 10, 10) == kRed && At(p, 60, 10) == kGreen && At(p, 36, 10) == kRed && p.DelayMs() == 70, "frame 2 made way for 1; 3 has a hole");
        Check(p.Next() && At(p, 60, 10) == kNone && At(p, 10, 10) == kRed && At(p, 1, 1) == kBlue, "frame 3 made way for nothing");
        Check(p.Next(), "and on to the first");
    }
    Write(L"outside.gif", Gif(20, 20, {{0, 0, 20, 20, kRed, 5, 2}, {10, 10, 20, 20, kGreen, 5, 2}, {30, 30, 5, 5, kBlue, 5, 2}}));
    Check(p.Open(g_dir + L"outside.gif") && p.Next() && At(p, 5, 5) == kNone && At(p, 19, 19) == kGreen && p.Next() && p.Next() && At(p, 5, 5) == kRed, "frames that hang over the edge");

    bool safe = true;
    for (size_t n = 0; n < gif.size(); n += 97) {  // a download that stopped halfway
        Write(L"cut.gif", Bytes(gif.begin(), gif.begin() + n));
        if (p.Open(g_dir + L"cut.gif"))
            for (int i = 0; i < 10; ++i) safe = (p.Next() || true) && p.pixels().size() == size_t{64} * 36 * 4 && safe;
    }
    Check(safe, "GIFs cut off anywhere");
    Write(L"junk.png", Bytes(5000, 'x'));
    Write(L"empty.png", {});
    Check(!p.Open(g_dir + L"junk.png") && !p.Open(g_dir + L"empty.png") && !p.Open(g_dir + L"none.png") && !p.Open(g_dir), "what isn't a picture is refused");
}

// ---- A real viewer ----

HANDLE g_job;
std::wstring g_viewer;

struct Shown {
    HANDLE process = nullptr;
    HWND window = nullptr;
    // A point of what's inside the window, from 0 to 1, and the alpha there.
    struct Point {
        Colour colour;
        int alpha, brightest;
    };
    std::vector<Point> Look(const std::vector<std::array<double, 2>>& points) const {
        Recorder recorder;
        std::vector<Point> out(points.size(), {kNone, -1, -1});
        if (!recorder.Start(window)) return out;
        const Recorder::Picture p = recorder.Snapshot();
        recorder.Stop();
        if (p.bgra.empty()) return out;
        RECT frame{}, client{};
        POINT origin{};
        DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame));
        GetClientRect(window, &client);
        ClientToScreen(window, &origin);
        for (size_t i = 0; i < points.size(); ++i) {
            const int x = origin.x - frame.left + static_cast<int>(points[i][0] * client.right), y = origin.y - frame.top + static_cast<int>(points[i][1] * client.bottom);
            if (x < 0 || y < 0 || x >= p.width || y >= p.height) continue;
            const uint8_t* c = &p.bgra[(static_cast<size_t>(y) * p.width + x) * 4];
            out[i] = {ColourOf(c[2], c[1], c[0]), c[3], std::max({c[0], c[1], c[2]})};
        }
        return out;
    }
};

Shown Open(int idle, const std::wstring& picture, const char* more = "") {
    const std::wstring ini = g_dir + L"viewer.ini";
    DeleteFileW(ini.c_str());
    char text[600];
    sprintf_s(text, "[viewer]\r\npanelVisible=0\r\nidle=%d\r\nidlePicture=%ls\r\n%s", idle, picture.empty() ? L"" : (g_dir + picture).c_str(), more);
    Write(L"viewer.ini", Bytes(text, text + strlen(text)));
    Shown s;
    DWORD pid = 0;
    s.process = Start(g_job, L"\"" + g_viewer + L"\"", &pid);
    for (int i = 0; s.process && i < 100 && !(s.window = ViewerWindow(pid)); ++i) Sleep(50);
    Sleep(1200);
    // It's see-through until there's something to show, which takes longer on a busy PC.
    const bool shows = idle == 1 || (idle == 2 && GetFileAttributesW((g_dir + picture).c_str()) != INVALID_FILE_ATTRIBUTES);
    for (int i = 0; shows && i < 50 && s.Look({{0.5, 0.5}})[0].alpha != 255; ++i) Sleep(100);
    return s;
}
void Close(Shown& s) {
    PostMessageW(s.window, WM_CLOSE, 0, 0);
    Check(WaitForSingleObject(s.process, 8000) == WAIT_OBJECT_0, "viewer closes");
    CloseHandle(s.process);
}

// The red and green picture is 10:3, in a window of 16:9: it covers the middle 53% of the height.
bool PictureThere(const Shown& s) {
    const auto p = s.Look({{0.05, 0.5}, {0.95, 0.5}, {0.25, 0.25}, {0.75, 0.75}, {0.5, 0.2}, {0.5, 0.8}});
    const bool ok = p[0].colour == kRed && p[1].colour == kGreen && p[2].colour == kRed && p[3].colour == kGreen && p[4].brightest == 0 && p[5].brightest == 0 && p[4].alpha == 255;
    if (!ok)
        for (const auto& q : p) printf("    colour %d, alpha %d, brightest %d\n", q.colour, q.alpha, q.brightest);
    return ok;
}

void TestWindow(const std::wstring& dir) {
    puts("nothing");
    Shown s = Open(0, L"wide.bmp");
    auto p = s.Look({{0.5, 0.5}, {0.1, 0.1}});
    Check(p[0].alpha == 0 && p[1].alpha == 0, "see-through");
    Close(s);
    puts("black");
    s = Open(1, L"");
    p = s.Look({{0.5, 0.5}, {0.1, 0.1}});
    Check(p[0].alpha == 255 && p[0].brightest == 0 && p[1].alpha == 255 && p[1].brightest == 0, "black, and not see-through");
    Close(s);

    puts("a picture");
    s = Open(2, L"wide.bmp");
    Check(PictureThere(s), "whole, in the middle, with black around it");
    RECT r{};
    GetWindowRect(s.window, &r);
    SetWindowPos(s.window, nullptr, 0, 0, (r.right - r.left) * 3 / 4, (r.bottom - r.top) * 3 / 4, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Sleep(500);
    Check(PictureThere(s), "the same in a smaller window");
    DWORD pid = 0;
    const HANDLE game = Start(g_job, L"\"" + dir + L"fake_game.exe\" \"" + dir + L"pox_layer.dll\" 60", &pid);
    Sleep(4000);
    wchar_t title[200] = {};
    GetWindowTextW(s.window, title, 200);
    Check(wcsstr(title, L"(game)") && !PictureThere(s), "a game takes its place");
    TerminateProcess(game, 0);
    Sleep(2500);
    Check(PictureThere(s), "and it's back after the game");
    Close(s);
    puts("a picture, with a fixed output size");
    s = Open(2, L"wide.bmp", "outputSize=1\r\n");
    Check(PictureThere(s), "the same");
    Close(s);

    puts("a GIF");
    Write(L"blink.gif", Gif(160, 90, {{0, 0, 160, 90, kRed, 30, 1}, {0, 0, 160, 90, kBlue, 30, 1}}));
    s = Open(2, L"blink.gif");
    {
        Recorder recorder;
        Check(recorder.Start(s.window), "recording");
        const Recorder::Result seen = recorder.Watch(3000);
        printf("  %d new pictures in 3 s, %d black\n", seen.changed, seen.black);
        Check(seen.changed >= 9 && seen.changed <= 12 && seen.black == 0, "changes every 0.3 s");
        recorder.Stop();
    }
    Close(s);

    puts("a picture that isn't there");
    DeleteFileW((g_dir + L"later.bmp").c_str());
    s = Open(2, L"later.bmp");
    p = s.Look({{0.5, 0.5}});
    Check(p[0].alpha == 0, "see-through");
    Write(L"later.bmp", RedGreenBmp(200, 60));
    Sleep(5500);
    Check(PictureThere(s), "shown once it is there");
    Check(DeleteFileW((g_dir + L"later.bmp").c_str()) != FALSE, "which can be deleted while it's shown");
    Close(s);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment();
    wchar_t self[MAX_PATH] = {}, temp[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring dir = std::wstring(self).substr(0, std::wstring(self).find_last_of(L'\\') + 1);
    g_viewer = argc > 1 ? argv[1] : dir + L"pox_viewer.exe";
    GetTempPathW(MAX_PATH, temp);
    g_dir = std::wstring(temp) + L"pox_idle_test\\";
    CreateDirectoryW(g_dir.c_str(), nullptr);
    SetEnvironmentVariableW(L"POX_VIEWER_TEST_DIR", g_dir.substr(0, g_dir.size() - 1).c_str());
    SetEnvironmentVariableW(L"POX_CAPTURE_TEST_SUFFIX", L".idletest");
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

    TestReading();
    TestWindow(dir);
    CloseHandle(g_job);
    printf(g_failed ? "test_idle: %d FAILED\n" : "test_idle: all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
