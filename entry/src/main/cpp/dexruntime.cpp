#include <AbilityKit/native_child_process.h>
#include <dlfcn.h>
#include <hilog/log.h>

namespace {
constexpr const char* Tag = "DexJniProbe";

void CheckSymbol(const char* library, const char* symbol)
{
    void* handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        OH_LOG_Print(LOG_APP, LOG_WARN, 0x0000, Tag,
                     "DLOPEN_FAIL library=%{public}s reason=%{public}s", library, dlerror());
        return;
    }
    dlerror();
    void* entry = dlsym(handle, symbol);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x0000, Tag,
                 "DLOPEN_OK library=%{public}s symbol=%{public}s present=%{public}d",
                 library, symbol, entry != nullptr);
    dlclose(handle);
}
}

extern "C" __attribute__((visibility("default"))) void CheckDexRuntime(NativeChildProcess_Args)
{
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x0000, Tag, "HAP_NATIVE_CHILD pointer_bytes=%{public}zu",
                 sizeof(void*));
    CheckSymbol("libdexjni_probe.so", "JNI_OnLoad");
    CheckSymbol("libdxprobe_art.so", "JNI_CreateJavaVM");
}
