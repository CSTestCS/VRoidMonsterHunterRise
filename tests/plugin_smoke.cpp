// Loads VRoidAvatar.dll with a fake REFramework host (no game) and runs its callbacks.
// Checks: initialization, data folder creation, settings/status files, background avatar loading.
// Usage (Windows/Wine): plugin_smoke.exe <path to VRoidAvatar.dll>   (place a .vrm in .\reframework\data\VRoidAvatar\avatars first)
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

extern "C" {
#include "../third_party/reframework/API.h"
}

static REFOnPreApplicationEntryCb g_begin_rendering{};
static REFOnPresentCb g_present{};

static void log_fn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    std::printf("\n");
    va_end(ap);
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    // a file of each kind for the menu lists (contents do not matter: the lists only look at the names)
    CreateDirectoryA("reframework", nullptr);
    CreateDirectoryA("reframework\\data", nullptr);
    CreateDirectoryA("reframework\\data\\VRoidAvatar", nullptr);
    CreateDirectoryA("reframework\\data\\VRoidAvatar\\avatars", nullptr);
    CreateDirectoryA("reframework\\data\\VRoidAvatar\\weapons", nullptr);
    std::ofstream("reframework\\data\\VRoidAvatar\\avatars\\smoke_test.vrm") << "x";
    std::ofstream("reframework\\data\\VRoidAvatar\\weapons\\smoke_test.FBX") << "x";
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::printf("FAIL: LoadLibrary %lu\n", GetLastError());
        return 1;
    }
    auto req = (REFPluginRequiredVersionFn)GetProcAddress(dll, "reframework_plugin_required_version");
    auto init = (REFPluginInitializeFn)GetProcAddress(dll, "reframework_plugin_initialize");
    if (!req || !init) {
        std::printf("FAIL: exports\n");
        return 1;
    }
    REFrameworkPluginVersion v{};
    req(&v);
    std::printf("requires plugin API %d.%d.%d\n", v.major, v.minor, v.patch);

    static REFrameworkPluginFunctions fns{};
    fns.on_pre_application_entry = [](const char* name, REFOnPreApplicationEntryCb cb) {
        std::printf("registered pre-entry '%s'\n", name);
        g_begin_rendering = cb;
        return true;
    };
    fns.on_post_application_entry = [](const char*, REFOnPostApplicationEntryCb) { return true; };
    fns.on_present = [](REFOnPresentCb cb) {
        g_present = cb;
        return true;
    };
    fns.on_device_reset = [](REFOnDeviceResetCb) { return true; };
    fns.log_info = log_fn;
    fns.log_warn = log_fn;
    fns.log_error = log_fn;

    static REFrameworkSDKFunctions sdkf{};
    sdkf.get_tdb = []() -> REFrameworkTDBHandle { return nullptr; };
    sdkf.get_managed_singleton = [](const char*) -> REFrameworkManagedObjectHandle { return nullptr; };
    sdkf.get_native_singleton = [](const char*) -> void* { return nullptr; };
    sdkf.typeof_ = [](const char*) -> REFrameworkManagedObjectHandle { return nullptr; };
    static REFrameworkTDB tdb{};
    static REFrameworkSDKData sdk{};
    sdk.functions = &sdkf;
    sdk.tdb = &tdb;

    static REFrameworkPluginVersion ver{1, 17, 0, "MHRISE"};
    static REFrameworkPluginInitializeParam p{};
    p.version = &ver;
    p.functions = &fns;
    p.renderer_data = nullptr;
    p.sdk = &sdk;

    if (!init(&p)) {
        std::printf("FAIL: init returned false\n");
        return 1;
    }
    if (!g_begin_rendering || !g_present) {
        std::printf("FAIL: callbacks not registered\n");
        return 1;
    }
    for (int i = 0; i < 400; ++i) {
        g_begin_rendering();
        g_present();
        Sleep(10);
    }

    std::ifstream f("reframework\\data\\VRoidAvatar\\status.json");
    if (!f) {
        std::printf("FAIL: no status.json\n");
        return 1;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    std::printf("status.json:\n%s\n", ss.str().c_str());
    // the menu lists: every .vrm in avatars and .fbx in weapons (the test folder has smoke_test.vrm / smoke_test.FBX)
    const std::string text = ss.str();
    const bool lists_ok = text.find("\"smoke_test.vrm\"") != std::string::npos && text.find("\"smoke_test.FBX\"") != std::string::npos;
    std::printf("avatar and weapon lists %s\n", lists_ok ? "ok" : "FAIL: files missing from the menu lists");
    if (!lists_ok) return 1;
    std::ifstream s("reframework\\data\\VRoidAvatar\\settings.json");
    std::printf("settings.json %s\n", s ? "present" : "MISSING");
    return 0;
}
