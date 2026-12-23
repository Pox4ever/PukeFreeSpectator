// Checks what the updater makes of versions and of GitHub's answers. tests\test_update.ps1 runs a whole update.
#include "../src/viewer/updater.h"

#include <cstdio>

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL %s\n", what);
        ++g_failed;
    }
}

const std::wstring kDownloads = L"https://github.com/Pox4ever/PukeFreeSpectator/releases/download/";
const std::string kHash = "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef";
std::string Json(const std::string& tag, const std::string& name, const std::string& url, const std::string& digest) {
    return "{\"tag_name\":\"" + tag + "\",\"draft\":false,\"assets\":[{\"name\":\"notes.txt\",\"digest\":null},{\"name\":\"" + name + "\",\"size\":3,\"digest\":" + digest +
           ",\"browser_download_url\":\"" + url + "\"}]}";
}
}  // namespace

int main() {
    // Two checks, each on a thread of its own that ends before the next, as in the viewer. Nothing else here may start COM:
    // that would hide the crash this once caused.
    for (int i = 0; i < 2; ++i)
        std::thread([] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            pox::ReleaseFromJson("{\"tag_name\":\"v1.2\",\"assets\":[]}", L"");
            CoUninitialize();
        }).join();
    using pox::Newer;
    Check(Newer(L"2026.12.24", L"2026.12.23"), "a later day is newer");
    Check(Newer(L"2027.1.1", L"2026.12.31"), "a later year too, whatever the month");
    Check(Newer(L"2026.12.23.1", L"2026.12.23"), "a second one on the same day");
    Check(Newer(L"2026.12.23.10", L"2026.12.23.9"), "10 comes after 9");
    Check(Newer(L"v2026.12.24", L"2026.12.23"), "with a v in front");
    Check(!Newer(L"2026.12.23", L"2026.12.23") && !Newer(L"2026.12.23.0", L"2026.12.23"), "the same isn't newer");
    Check(!Newer(L"2026.09.30", L"2026.12.23") && !Newer(L"2026.9.30", L"2026.12.23"), "an older one isn't either");
    for (const wchar_t* bad : {L"", L"v", L"latest", L"2026..12", L"2026.12.", L".1", L"2026.12.23-beta", L"..\\..\\x", L"1.2.3.4.5.6.7", L"999999999999"})
        Check(pox::VersionParts(bad).empty() && !Newer(bad, L"2026.12.23") && !Newer(L"2026.12.23", bad), "not a version");

    const std::string zip = "PukeFreeSpectator-2026.12.24.zip", url = "https://github.com/Pox4ever/PukeFreeSpectator/releases/download/v2026.12.24/" + zip, digest = "\"sha256:" + kHash + "\"";
    const auto good = pox::ReleaseFromJson(Json("v2026.12.24", zip, url, digest), kDownloads);
    Check(good && good->version == L"2026.12.24" && good->url == winrt::to_hstring(url) && good->sha256 == L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "a normal answer");
    const auto refused = [&](const std::string& json) { return !pox::ReleaseFromJson(json, kDownloads); };
    Check(refused(Json("v2026.12.24", zip, url, "null")), "no SHA-256");
    Check(refused(Json("v2026.12.24", zip, url, "\"sha256:abc\"")), "a short SHA-256");
    Check(refused(Json("v2026.12.24", zip, url, "\"sha256:" + kHash.substr(1) + "\\\"\"")), "a SHA-256 with something else in it");
    Check(refused(Json("v2026.12.24", zip, "https://example.com/" + zip, digest)), "a download from elsewhere");
    Check(refused(Json("v2026.12.24", "PukeFreeSpectator-2026.12.25.zip", url, digest)), "another version's package");
    Check(refused(Json("nightly", zip, url, digest)), "a tag that isn't a version");
    for (const char* bad : {"", "[]", "null", "{}", "{\"tag_name\":5}", "{\"tag_name\":\"v1.2\"}", "{\"tag_name\":\"v1.2\",\"assets\":{}}", "{\"tag_name\":\"v1.2\",\"assets\":[1,null]}", "<html>"})
        Check(refused(bad), "not an answer at all");

    Check(pox::Sha256({'a', 'b', 'c'}) == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of abc");
    std::vector<uint8_t> data;
    Check(pox::HttpGet(L"http://localhost:9/", 100, &data) == 0, "only https outside tests");
    printf(g_failed ? "test_update: %d FAILED\n" : "test_update: all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
