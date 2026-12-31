#include <mutex>
#include <AbilityKit/native_child_process.h>
#include <dlfcn.h>
#include <hilog/log.h>
#include "jni.h"
#include "guest_looper.h"

bool AuditGuestVideoSurface();
bool AuditVideoOverlay();

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstring>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <zlib.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include <sys/prctl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>

namespace {
struct FrameAudit {
    AChoreographer* source;
    std::thread::id owner = std::this_thread::get_id();
    int64_t previous = 0;
    int frames = 0;
    int periods = 0;
    bool valid = true;
};

void AuditFrameTime(int64_t time, void* context)
{
    auto& audit = *static_cast<FrameAudit*>(context);
    if (audit.owner != std::this_thread::get_id() || time <= audit.previous) {
        audit.valid = false;
        return;
    }
    audit.previous = time;
    if (++audit.frames == 1) AChoreographer_postFrameCallback64(audit.source, AuditFrameTime, context);
}

void AuditRefreshPeriod(int64_t period, void* context)
{
    auto& audit = *static_cast<FrameAudit*>(context);
    if (audit.owner != std::this_thread::get_id() || period <= 0) audit.valid = false;
    ++audit.periods;
    AChoreographer_unregisterRefreshRateCallback(audit.source, AuditRefreshPeriod, context);
}

bool AuditNdkVsync()
{
    bool passed = false;
    std::thread worker([&] {
        auto* looper = ALooper_prepare(1);
        auto* source = AChoreographer_getInstance();
        if (!looper || !source || source != AChoreographer_getInstance()) return;
        FrameAudit audit{source};
        AChoreographer_postFrameCallback64(source, AuditFrameTime, &audit);
        AChoreographer_registerRefreshRateCallback(source, AuditRefreshPeriod, &audit);
        for (int i = 0; i < 6 && audit.frames < 2 && audit.valid; ++i)
            if (ALooper_pollOnce(400, nullptr, nullptr, nullptr) == -4) return;
        passed = audit.valid && audit.frames == 2 && audit.periods == 1;
        ALooper_release(looper);
    });
    worker.join();
    // Exercise teardown while the host may still have a frame in flight.
    std::thread teardown([] {
        ALooper_prepare(1);
        AChoreographer_postFrameCallback64(AChoreographer_getInstance(), [](int64_t, void*) {}, nullptr);
    });
    teardown.join();
    return passed;
}
}  // namespace

bool RegisterFrameworkQueue(JNIEnv* env);
bool RegisterGuestAudio(JNIEnv* env);
bool RegisterGuestDisplay(JNIEnv* env);
bool RegisterGuestVectorGraphics(JNIEnv* env);
bool RegisterGuestRenderNode(JNIEnv* env);
bool RegisterGuestFonts(JNIEnv* env);
bool RegisterGuestTextLayout(JNIEnv* env);
bool RegisterGuestMotionEvents(JNIEnv* env);
bool RegisterGuestSockets(JNIEnv* env);
bool RegisterGuestIme(JNIEnv* env);
bool RegisterFrameworkLog(JNIEnv* env);
bool RegisterFrameworkBinder(JNIEnv* env);
bool RegisterFrameworkParcel(JNIEnv* env);

bool RegisterGuestKeyStore(JNIEnv* env);

namespace {
using CreateJavaVm = jint (*)(JavaVM**, JNIEnv**, void*);

struct Probe {
    const char* tag;
    const char* mainClass;
    const char* file;
    const char* prefix;
    const char* completion;
    bool framework;
    const char* logName = "art";
};

constexpr Probe JniProbe{
    "A2ohDexProbe", "org/example/dexjniprobe/DexJniProbe", "dexjni-probe.dex",
    "DEX_JNI: ", "DEX_JNI: ROUNDTRIP_PASS", false
};
constexpr Probe FrameworkProbe{
    "A2ohFramework", "org/example/frameworkprobe/ResourceAudit", "framework-probe.apk",
    "FRAMEWORK: ", "FRAMEWORK: FRAMEWORK_AUDIT_PASS", true
};

constexpr Probe BinderServer{
    "A2ohBinderServer", "org/example/frameworkprobe/BinderTransactionAudit", "framework-probe.apk",
    "BINDER_SERVER: ", "BINDER_SERVER: COMPLETE", true, "binder-server"
};

constexpr Probe CloudProbe{
    "A2ohCloudLaunch", "org/example/frameworkprobe/CloudStartupDiagnostic", "StarRailCloud_4.8.0.apk",
    "CLOUD: ", "CLOUD: DIAGNOSTIC_COMPLETE", true, "cloud-startup"
};

bool RunJavaMain(JNIEnv* env, const char* mainClass, const std::string& inputPath)
{
    jclass probe = env->FindClass(mainClass);

    if (env->ExceptionCheck() || !probe) {
        env->ExceptionDescribe();
        return false;
    }
    jmethodID main = env->GetStaticMethodID(probe, "main", "([Ljava/lang/String;)V");
    if (env->ExceptionCheck() || !main) {
        env->ExceptionDescribe();
        return false;
    }
    jclass stringClass = env->FindClass("java/lang/String");
    if (env->ExceptionCheck() || !stringClass) {
        env->ExceptionDescribe();
        return false;
    }
    jstring argument = env->NewStringUTF(inputPath.c_str());
    if (env->ExceptionCheck() || !argument) {
        env->ExceptionDescribe();
        return false;
    }
    jobjectArray args = env->NewObjectArray(1, stringClass, argument);
    if (env->ExceptionCheck() || !args) {
        env->ExceptionDescribe();
        return false;
    }
    env->CallStaticVoidMethod(probe, main, args);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        return false;
    }
    return true;
}

bool ReadSampleResult(const std::string& path, const Probe& probe)
{
    std::ifstream input(path);
    bool passed = false;
    for (std::string line; std::getline(input, line);) {
        if (line.rfind(probe.prefix, 0) == 0) {
            OH_LOG_Print(LOG_APP, LOG_INFO, 0, probe.tag, "%{public}s", line.c_str());
            passed |= line.rfind(probe.completion, 0) == 0;
        }
    }
    return passed;
}

// Exercise the 4.8.0 decoder with synthetic wire data only. Both strings fit
// Android arm64 libc++'s short representation, avoiding cross-runtime ownership.
bool AuditGuestBase64(void* library)
{
    struct alignas(8) ShortString {
        unsigned char sizeTimesTwo;
        unsigned char bytes[23];
    };
    static_assert(sizeof(ShortString) == 24);
    using Decode = ShortString (*)(const ShortString&);
    auto decode = reinterpret_cast<Decode>(dlsym(library,
        "_ZN6common11string_util13base64_decodeERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"));
    if (!decode) return false;

    // Empty embedded message and an unknown bytes field. Include Z, z, 9,
    // both non-alphanumeric digits, padding and embedded zero bytes.
    constexpr ShortString input{32, "CgD6BwcAZz9+/AA="};
    constexpr unsigned char expected[] = {10, 0, 250, 7, 7, 0, 103, 63, 126, 252, 0};
    const ShortString output = decode(input);
    return output.sizeTimesTwo == 2 * sizeof(expected) &&
           std::memcmp(output.bytes, expected, sizeof(expected)) == 0;
}

// Run in the isolated framework probe, without running SDK Java code or submitting a request.
void AuditCloudLibraries(const char* tag)
{
    for (const char* module : {"libclient_core_jni.so", "libclient_core_impl.so"}) {
        void* library = dlopen(module, RTLD_NOW | RTLD_LOCAL);
        if (!library) {
            const char* error = dlerror();
            const char* category = !error ? "unknown" :
                std::strstr(error, "symbol not found") ? "symbol" :
                std::strstr(error, "shared library") ? "dependency" : "loader";
            OH_LOG_Print(LOG_APP, LOG_WARN, 0, tag, "SDK_LINK_FAILED module=%{public}s type=%{public}s",
                         module, category);
            return;
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "SDK_LINK_PASS module=%{public}s", module);
        if (std::strcmp(module, "libclient_core_impl.so") == 0) {
            const bool decoded = AuditGuestBase64(library);
            OH_LOG_Print(LOG_APP, decoded ? LOG_INFO : LOG_ERROR, 0, tag,
                         "SDK_BASE64_%{public}s", decoded ? "PASS" : "FAILED");
        }
        dlclose(library);
    }
}

void LogRuntimeErrors(const std::string& path, const char* tag)
{
    std::ifstream input(path);
    int remaining = 14;
    for (std::string line; remaining > 0 && std::getline(input, line);) {
        if (line.find("UnsatisfiedLinkError") != std::string::npos ||
            line.find("NoClassDefFoundError") != std::string::npos ||
            line.find("ClassNotFoundException") != std::string::npos ||
            line.find("ExceptionInInitializerError") != std::string::npos ||
            line.find("Rejecting re-init") != std::string::npos ||
            line.find("Caused by:") != std::string::npos || line.rfind("CLOUD_NATIVE_LOAD ", 0) == 0) {
            OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "ART_DIAGNOSTIC %{public}s", line.c_str());
            --remaining;
        }
    }
}

void SetGuestProcessName(JNIEnv* env, jclass, jstring name)
{
    if (!name) {
        if (jclass type = env->FindClass("java/lang/NullPointerException")) {
            env->ThrowNew(type, "Missing guest process name");
            env->DeleteLocalRef(type);
        }
        return;
    }
    const char* chars = env->GetStringUTFChars(name, nullptr);
    if (!chars) {
        return;
    }
    // The host owns the process argv. Apply the guest label to this native child thread.
    const int rc = prctl(PR_SET_NAME, chars, 0L, 0L, 0L);
    env->ReleaseStringUTFChars(name, chars);
    if (rc != 0) {
        if (jclass type = env->FindClass("java/lang/IllegalStateException")) {
            env->ThrowNew(type, "Could not label guest startup thread");
            env->DeleteLocalRef(type);
        }
    }
}

void ThrowByName(JNIEnv* env, const char* name, const char* detail)
{
    if (jclass type = env->FindClass(name)) {
        env->ThrowNew(type, detail);
        env->DeleteLocalRef(type);
    }
}

jint GuestThreadId(JNIEnv*, jobject)
{
    return static_cast<jint>(syscall(SYS_gettid));
}

bool CheckGuestThread(JNIEnv* env, jint tid)
{
    if (tid > 0 && access(("/proc/self/task/" + std::to_string(tid)).c_str(), F_OK) == 0) return true;
    ThrowByName(env, "java/lang/IllegalArgumentException", "Thread is outside the guest process");
    return false;
}

void SetGuestThreadPriority(JNIEnv* env, jclass, jint tid, jint priority)
{
    if (!CheckGuestThread(env, tid)) return;
    if (priority < -20 || priority > 19) {
        ThrowByName(env, "java/lang/IllegalArgumentException", "Invalid Linux thread priority");
        return;
    }
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), priority) == 0) return;
    const int error = errno;
    ThrowByName(env, error == EACCES || error == EPERM ? "java/lang/SecurityException"
                                                     : "java/lang/IllegalArgumentException",
                "Host rejected the requested thread priority");
}

void SetCurrentGuestThreadPriority(JNIEnv* env, jclass type, jint priority)
{
    SetGuestThreadPriority(env, type, GuestThreadId(env, nullptr), priority);
}

jint GetGuestThreadPriority(JNIEnv* env, jclass, jint tid)
{
    if (!CheckGuestThread(env, tid)) return 0;
    errno = 0;
    const int priority = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    if (errno) ThrowByName(env, "java/lang/IllegalArgumentException", "Could not read the host thread priority");
    return priority;
}

bool RegisterGuestProcess(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"setArgV0", "(Ljava/lang/String;)V", reinterpret_cast<void*>(SetGuestProcessName)},
        {"setThreadPriority", "(II)V", reinterpret_cast<void*>(SetGuestThreadPriority)},
        {"setThreadPriority", "(I)V", reinterpret_cast<void*>(SetCurrentGuestThreadPriority)},
        {"getThreadPriority", "(I)I", reinterpret_cast<void*>(GetGuestThreadPriority)},
    };
    jclass process = env->FindClass("android/os/Process");
    if (!process) {
        return false;
    }
    const jint status = env->RegisterNatives(process, methods, sizeof(methods) / sizeof(methods[0]));
    env->DeleteLocalRef(process);
    return status == JNI_OK && !env->ExceptionCheck();
}

// Process-local HWUI startup policy, retained until a renderer is bound.
bool guestRendererDebugging = false;
bool guestRenderThreadAnimations = true;

void SetGuestRenderThreadAnimations(JNIEnv*, jclass, jboolean enabled)
{
    guestRenderThreadAnimations = enabled == JNI_TRUE;
}

void SetGuestRendererDebugging(JNIEnv*, jclass, jboolean enabled)
{
    guestRendererDebugging = enabled == JNI_TRUE;
    std::printf("CLOUD: HWUI_DEBUGGING enabled=%s\n", guestRendererDebugging ? "true" : "false");
}

// HWUI and the driver loader consume this state when a guest surface is bound.
std::string guestShaderCache;
std::string guestSkiaCache;
std::string guestGpuLayers;

std::string CopyGuestText(JNIEnv* env, jstring value)
{
    if (!value) return {};
    const char* bytes = env->GetStringUTFChars(value, nullptr);
    if (!bytes) return {};
    std::string text(bytes);
    env->ReleaseStringUTFChars(value, bytes);
    return text;
}

void SetGuestShaderCaches(JNIEnv* env, jclass, jstring shaders, jstring skia)
{
    guestShaderCache = CopyGuestText(env, shaders);
    guestSkiaCache = CopyGuestText(env, skia);
}

void SetGuestGpuLayers(JNIEnv* env, jclass, jobject, jstring paths)
{
    guestGpuLayers = CopyGuestText(env, paths);
}

jboolean GuestGpuDebuggingAllowed(JNIEnv*, jclass)
{
    // No guest Vulkan/GLES layers are loaded in the application bootstrap.
    return JNI_FALSE;
}

void RecordGuestGpuStats(JNIEnv* env, jclass, jstring requestedDriver, jstring, jlong, jlong,
                         jstring, jint vulkanVersion)
{
    const auto driver = CopyGuestText(env, requestedDriver);
    std::printf("CLOUD: GRAPHICS_POLICY requestedDriver=%s vulkan=%d\n", driver.c_str(), vulkanVersion);
}

void RecordGuestGraphicsLaunch(JNIEnv*, jclass)
{
    // GraphicsEnv's Android GPU statistics service is absent from this guest.
    std::printf("CLOUD: GRAPHICS_LAUNCH_HINT gpuStats=unavailable\n");
}

void SetGuestHighContrastText(JNIEnv* env, jclass, jboolean enabled)
{
    // The presentation-only guest currently exposes no high-contrast accessibility mode.
    if (enabled) ThrowByName(env, "java/lang/UnsupportedOperationException", "Guest high-contrast text is unavailable");
}

bool RegisterGuestRendererPolicy(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"nSetDebuggingEnabled", "(Z)V", reinterpret_cast<void*>(SetGuestRendererDebugging)},
        {"nHackySetRTAnimationsEnabled", "(Z)V", reinterpret_cast<void*>(SetGuestRenderThreadAnimations)},
        {"nSetHighContrastText", "(Z)V", reinterpret_cast<void*>(SetGuestHighContrastText)},
        {"setupShadersDiskCache", "(Ljava/lang/String;Ljava/lang/String;)V", reinterpret_cast<void*>(SetGuestShaderCaches)},
    };
    jclass renderer = env->FindClass("android/graphics/HardwareRenderer");
    if (!renderer) {
        return false;
    }
    const jint status = env->RegisterNatives(renderer, methods, sizeof(methods) / sizeof(methods[0]));
    env->DeleteLocalRef(renderer);
    if (status != JNI_OK || env->ExceptionCheck()) return false;
    const JNINativeMethod graphics[] = {
        {"isDebuggable", "()Z", reinterpret_cast<void*>(GuestGpuDebuggingAllowed)},
        {"setLayerPaths", "(Ljava/lang/ClassLoader;Ljava/lang/String;)V", reinterpret_cast<void*>(SetGuestGpuLayers)},
        {"setGpuStats", "(Ljava/lang/String;Ljava/lang/String;JJLjava/lang/String;I)V", reinterpret_cast<void*>(RecordGuestGpuStats)},
        {"hintActivityLaunch", "()V", reinterpret_cast<void*>(RecordGuestGraphicsLaunch)},
    };
    jclass environment = env->FindClass("android/os/GraphicsEnvironment");
    if (!environment) return false;
    const jint graphicsStatus = env->RegisterNatives(environment, graphics, sizeof(graphics) / sizeof(graphics[0]));
    env->DeleteLocalRef(environment);
    return graphicsStatus == JNI_OK && !env->ExceptionCheck();
}

jstring CreateGuestLibraryNamespace(JNIEnv* env, jclass, jobject loader, jint, jstring libPath,
                                    jstring permitted, jboolean shared, jstring dexPath)
{
    const char* data = std::getenv("ANDROID_DATA");
    if (!data || !loader || shared == JNI_TRUE) {
        return env->NewStringUTF("Unsupported shared guest namespace");
    }
    const std::string root(data);
    const auto code = CopyGuestText(env, dexPath);
    const auto libraries = CopyGuestText(env, libPath);
    const auto access = CopyGuestText(env, permitted);
    const auto appLib = root + "/guest-libs/arm64";
    const auto apkLib = root + "/StarRailCloud_4.8.0.apk!/lib/arm64-v8a";
    if (code != root + "/StarRailCloud_4.8.0.apk" ||
        (libraries != appLib && libraries != appLib + ":" + apkLib) ||
        (!access.empty() && access != root + "/guest-data")) {
        return env->NewStringUTF("Unexpected library path for private guest application");
    }
    // The existing native loader applies its packaged library policy in the isolated process.
    std::printf("CLOUD: CLASSLOADER_NAMESPACE_PRIVATE\n");
    return nullptr;
}

bool RegisterGuestClassLoader(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"createClassloaderNamespace", "(Ljava/lang/ClassLoader;ILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;)Ljava/lang/String;",
         reinterpret_cast<void*>(CreateGuestLibraryNamespace)},
    };
    jclass type = env->FindClass("com/android/internal/os/ClassLoaderFactory");
    if (!type) return false;
    const jint status = env->RegisterNatives(type, methods, 1);
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}

void SetGuestFileAttribute(JNIEnv* env, jobject, jstring file, jstring name, jbyteArray value, jint flags)
{
    const auto path = CopyGuestText(env, file);
    const auto attribute = CopyGuestText(env, name);
    if (env->ExceptionCheck()) return;
    int error = EINVAL;
    if (file && name && value) {
        const jsize count = env->GetArrayLength(value);
        jbyte* bytes = env->GetByteArrayElements(value, nullptr);
        if (!bytes && count != 0) return;
        const int status = setxattr(path.c_str(), attribute.c_str(), bytes, count, flags);
        error = status == 0 ? 0 : errno;
        if (bytes) env->ReleaseByteArrayElements(value, bytes, JNI_ABORT);
    }
    if (error == 0) return;
    jclass exception = env->FindClass("android/system/ErrnoException");
    if (!exception) return;
    const auto constructor = env->GetMethodID(exception, "<init>", "(Ljava/lang/String;I)V");
    if (!constructor) return;
    jstring syscall = env->NewStringUTF("setxattr");
    if (!syscall) return;
    auto thrown = static_cast<jthrowable>(env->NewObject(exception, constructor, syscall, error));
    if (thrown) env->Throw(thrown);
}

jobject GuestStatVfs(JNIEnv* env, jobject, jstring input)
{
    if (!input) {
        ThrowByName(env, "java/lang/NullPointerException", "Missing filesystem path");
        return nullptr;
    }
    auto path = CopyGuestText(env, input);
    if (env->ExceptionCheck()) return nullptr;
    if (path == "/data") {
        if (const char* root = std::getenv("ANDROID_DATA")) path = root;
    }
    struct statvfs result{};
    if (statvfs(path.c_str(), &result) != 0) {
        const int error = errno;
        jclass exception = env->FindClass("android/system/ErrnoException");
        if (!exception) return nullptr;
        jmethodID constructor = env->GetMethodID(exception, "<init>", "(Ljava/lang/String;I)V");
        if (!constructor) return nullptr;
        jstring operation = env->NewStringUTF("statvfs");
        if (operation) {
            auto thrown = static_cast<jthrowable>(env->NewObject(exception, constructor, operation, error));
            if (thrown) env->Throw(thrown);
        }
        return nullptr;
    }
    jclass type = env->FindClass("android/system/StructStatVfs");
    if (!type) return nullptr;
    jmethodID constructor = env->GetMethodID(type, "<init>", "(JJJJJJJJJJJ)V");
    if (!constructor) return nullptr;
    return env->NewObject(type, constructor, static_cast<jlong>(result.f_bsize),
        static_cast<jlong>(result.f_frsize), static_cast<jlong>(result.f_blocks),
        static_cast<jlong>(result.f_bfree), static_cast<jlong>(result.f_bavail),
        static_cast<jlong>(result.f_files), static_cast<jlong>(result.f_ffree),
        static_cast<jlong>(result.f_favail), static_cast<jlong>(result.f_fsid),
        static_cast<jlong>(result.f_flag), static_cast<jlong>(result.f_namemax));
}

jobjectArray GuestGetAddrInfo(JNIEnv* env, jobject, jstring name, jobject hintsObject, jint netId)
{
    if (netId != 0) {
        ThrowByName(env, "java/lang/UnsupportedOperationException", "Guest DNS supports the host default network");
        return nullptr;
    }
    const std::string hostname = name ? CopyGuestText(env, name) : std::string();
    struct addrinfo hints{};
    if (hintsObject) {
        jclass type = env->GetObjectClass(hintsObject);
        auto read = [&](const char* field) { return env->GetIntField(hintsObject, env->GetFieldID(type, field, "I")); };
        const int guestFlags = read("ai_flags");
        jclass constants = env->FindClass("android/system/OsConstants");
        const struct { int host; const char* guest; } flags[] = {
            {AI_PASSIVE, "AI_PASSIVE"}, {AI_CANONNAME, "AI_CANONNAME"}, {AI_NUMERICHOST, "AI_NUMERICHOST"},
            {AI_V4MAPPED, "AI_V4MAPPED"}, {AI_ALL, "AI_ALL"}, {AI_ADDRCONFIG, "AI_ADDRCONFIG"},
            {AI_NUMERICSERV, "AI_NUMERICSERV"}
        };
        for (const auto& entry : flags) {
            jint value = env->GetStaticIntField(constants, env->GetStaticFieldID(constants, entry.guest, "I"));
            if (guestFlags & value) hints.ai_flags |= entry.host;
        }
        env->DeleteLocalRef(constants);
        hints.ai_family = read("ai_family");
        hints.ai_socktype = read("ai_socktype");
        hints.ai_protocol = read("ai_protocol");
        env->DeleteLocalRef(type);
    }
    if (env->ExceptionCheck()) return nullptr;
    struct addrinfo* result = nullptr;
    int status = getaddrinfo(name ? hostname.c_str() : nullptr, nullptr, &hints, &result);
    if (status != 0) {
        jclass type = env->FindClass("android/system/GaiException");
        jmethodID init = env->GetMethodID(type, "<init>", "(Ljava/lang/String;I)V");
        jstring operation = env->NewStringUTF("getaddrinfo");
        jclass constants = env->FindClass("android/system/OsConstants");
        const struct { int host; const char* guest; } errors[] = {
            {EAI_AGAIN, "EAI_AGAIN"}, {EAI_BADFLAGS, "EAI_BADFLAGS"}, {EAI_FAIL, "EAI_FAIL"},
            {EAI_FAMILY, "EAI_FAMILY"}, {EAI_MEMORY, "EAI_MEMORY"}, {EAI_NONAME, "EAI_NONAME"},
            {EAI_SERVICE, "EAI_SERVICE"}, {EAI_SOCKTYPE, "EAI_SOCKTYPE"}, {EAI_SYSTEM, "EAI_SYSTEM"},
            {EAI_OVERFLOW, "EAI_OVERFLOW"}
        };
        const char* guestError = "EAI_FAIL";
        for (const auto& entry : errors) if (entry.host == status) guestError = entry.guest;
        jint code = env->GetStaticIntField(constants, env->GetStaticFieldID(constants, guestError, "I"));
        auto error = static_cast<jthrowable>(env->NewObject(type, init, operation, code));
        if (error) env->Throw(error);
        std::printf("CLOUD: GUEST_DNS_FAILURE status=%d\n", status);
        return nullptr;
    }
    jclass addressType = env->FindClass("java/net/InetAddress");
    jclass ipv6Type = env->FindClass("java/net/Inet6Address");
    jmethodID getAddress = env->GetStaticMethodID(addressType, "getByAddress", "([B)Ljava/net/InetAddress;");
    jmethodID getAddress6 = env->GetStaticMethodID(ipv6Type, "getByAddress", "(Ljava/lang/String;[BI)Ljava/net/Inet6Address;");
    std::vector<jobject> addresses;
    for (const addrinfo* item = result; item && !env->ExceptionCheck(); item = item->ai_next) {
        if (item->ai_family != AF_INET && item->ai_family != AF_INET6) continue;
        const bool six = item->ai_family == AF_INET6;
        const sockaddr_in6* v6 = reinterpret_cast<const sockaddr_in6*>(item->ai_addr);
        const sockaddr_in* v4 = reinterpret_cast<const sockaddr_in*>(item->ai_addr);
        const jsize length = six ? 16 : 4;
        const void* raw = six ? static_cast<const void*>(&v6->sin6_addr) : static_cast<const void*>(&v4->sin_addr);
        jbyteArray bytes = env->NewByteArray(length);
        env->SetByteArrayRegion(bytes, 0, length, static_cast<const jbyte*>(raw));
        jobject address = six ? env->CallStaticObjectMethod(ipv6Type, getAddress6, nullptr, bytes, jint(v6->sin6_scope_id))
                              : env->CallStaticObjectMethod(addressType, getAddress, bytes);
        env->DeleteLocalRef(bytes);
        if (address) addresses.push_back(address);
    }
    freeaddrinfo(result);
    if (env->ExceptionCheck()) return nullptr;
    jobjectArray output = env->NewObjectArray(addresses.size(), addressType, nullptr);
    for (size_t i = 0; i < addresses.size(); ++i) {
        env->SetObjectArrayElement(output, i, addresses[i]);
        env->DeleteLocalRef(addresses[i]);
    }
    std::printf("CLOUD: GUEST_DNS_RESOLVED addresses=%zu\n", addresses.size());
    return output;
}

bool RegisterGuestLinux(JNIEnv* env)
{
    const JNINativeMethod config[] = {
        {"android_getaddrinfo", "(Ljava/lang/String;Landroid/system/StructAddrinfo;I)[Ljava/net/InetAddress;", reinterpret_cast<void*>(GuestGetAddrInfo)},
        {"setxattr", "(Ljava/lang/String;Ljava/lang/String;[BI)V", reinterpret_cast<void*>(SetGuestFileAttribute)},
        {"gettid", "()I", reinterpret_cast<void*>(GuestThreadId)},
        {"statvfs", "(Ljava/lang/String;)Landroid/system/StructStatVfs;", reinterpret_cast<void*>(GuestStatVfs)},
    };
    jclass type = env->FindClass("libcore/io/Linux");
    if (!type) return false;
    const jint status = env->RegisterNatives(type, config, sizeof(config) / sizeof(config[0]));
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}

// Android lifecycle methods emit EventLog records before dispatching post-lifecycle callbacks.
// Record the tag and payload in the host log so the call has a real local destination.
jint LogGuestEvent(jint tag, const std::string& payload)
{
    const int status = OH_LOG_Print(LOG_APP, LOG_INFO, 0, "A2ohEventLog", "tag=%{public}d %{public}s", tag, payload.c_str());
    return status < 0 ? -1 : static_cast<jint>(payload.size());
}
jint GuestEventInt(JNIEnv*, jclass, jint tag, jint value) { return LogGuestEvent(tag, std::to_string(value)); }
jint GuestEventLong(JNIEnv*, jclass, jint tag, jlong value) { return LogGuestEvent(tag, std::to_string(value)); }
jint GuestEventFloat(JNIEnv*, jclass, jint tag, jfloat value) { return LogGuestEvent(tag, std::to_string(value)); }
jint GuestEventString(JNIEnv* env, jclass, jint tag, jstring text) {
    return LogGuestEvent(tag, text ? CopyGuestText(env, text) : "null");
}
jint GuestEventArray(JNIEnv* env, jclass, jint tag, jobjectArray data) {
    std::string payload;
    jclass object = env->FindClass("java/lang/Object");
    if (!object) return -1;
    jmethodID toString = env->GetMethodID(object, "toString", "()Ljava/lang/String;");
    env->DeleteLocalRef(object);
    if (!toString) return -1;
    if (data) for (jsize i = 0, count = env->GetArrayLength(data); i < count; ++i) {
        if (i) payload += ", ";
        jobject value = env->GetObjectArrayElement(data, i);
        if (value) {
            jstring str = static_cast<jstring>(env->CallObjectMethod(value, toString));
            if (str) { payload += CopyGuestText(env, str); env->DeleteLocalRef(str); }
            env->DeleteLocalRef(value);
            if (env->ExceptionCheck()) return -1;
        } else payload += "null";
        if (payload.size() > 3500) { payload.resize(3500); break; }
    }
    return LogGuestEvent(tag, payload);
}
bool RegisterGuestEventLog(JNIEnv* env) {
    const JNINativeMethod methods[] = {
        {"writeEvent", "(II)I", reinterpret_cast<void*>(GuestEventInt)},
        {"writeEvent", "(IJ)I", reinterpret_cast<void*>(GuestEventLong)},
        {"writeEvent", "(IF)I", reinterpret_cast<void*>(GuestEventFloat)},
        {"writeEvent", "(ILjava/lang/String;)I", reinterpret_cast<void*>(GuestEventString)},
        {"writeEvent", "(I[Ljava/lang/Object;)I", reinterpret_cast<void*>(GuestEventArray)},
    };
    jclass type = env->FindClass("android/util/EventLog");
    if (!type) return false;
    bool ok = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}

void GuestPropertyCallbackRegistration(JNIEnv*, jclass)
{
    // The guest property snapshot is immutable. Java keeps the registered callbacks and the
    // explicit report function below can notify them without modifying the host properties.
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "A2ohEventLog", "guest system property callback registered");
}
void GuestReportPropertyChange(JNIEnv* env, jclass type)
{
    jmethodID callback = env->GetStaticMethodID(type, "callChangeCallbacks", "()V");
    if (callback) env->CallStaticVoidMethod(type, callback);
}
bool RegisterGuestPropertyCallbacks(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"native_add_change_callback", "()V", reinterpret_cast<void*>(GuestPropertyCallbackRegistration)},
        {"native_report_sysprop_change", "()V", reinterpret_cast<void*>(GuestReportPropertyChange)},
    };
    jclass type = env->FindClass("android/os/SystemProperties");
    if (!type) return false;
    bool ok = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}

bool CheckGuestArrayRange(JNIEnv* env, jobject primitive, jint elementOffset, jint width,
                          jbyteArray bytes, jint byteOffset, jint count)
{
    if (!primitive || !bytes) {
        ThrowByName(env, "java/lang/NullPointerException", "Missing array for bulk copy");
        return false;
    }
    struct ArrayType {
        const char* signature;
        jint width;
    };
    constexpr ArrayType types[]{{"[B", 1}, {"[Z", 1}, {"[C", 2}, {"[S", 2},
                                {"[I", 4}, {"[F", 4}, {"[J", 8}, {"[D", 8}};
    bool compatible = false;
    for (const auto& type : types) {
        if (type.width != width) continue;
        jclass arrayClass = env->FindClass(type.signature);
        if (!arrayClass) return false;
        compatible = env->IsInstanceOf(primitive, arrayClass) == JNI_TRUE;
        env->DeleteLocalRef(arrayClass);
        if (compatible) break;
    }
    if (!compatible) {
        ThrowByName(env, "java/lang/IllegalArgumentException", "Array and element width do not match");
        return false;
    }
    const auto elements = env->GetArrayLength(static_cast<jarray>(primitive));
    const auto byteLength = env->GetArrayLength(bytes);
    if (elementOffset < 0 || elementOffset > elements || byteOffset < 0 || byteOffset > byteLength ||
        count < 0 || count % width != 0 || count / width > elements - elementOffset ||
        count > byteLength - byteOffset) {
        ThrowByName(env, "java/lang/ArrayIndexOutOfBoundsException", "Invalid bulk array copy range");
        return false;
    }
    return true;
}

void CopyGuestArray(JNIEnv* env, jobject primitive, jint elementOffset, jint count, jbyteArray bytes,
                    jint byteOffset, jint width, jboolean swap, bool intoPrimitive)
{
    if (!CheckGuestArrayRange(env, primitive, elementOffset, width, bytes, byteOffset, count) || count == 0) return;
    jbyte* byteData = env->GetByteArrayElements(bytes, nullptr);
    if (!byteData) return;
    auto primitiveArray = static_cast<jarray>(primitive);
    auto* primitiveData = static_cast<jbyte*>(env->GetPrimitiveArrayCritical(primitiveArray, nullptr));
    if (primitiveData) {
        auto* values = primitiveData + static_cast<size_t>(elementOffset) * width;
        auto* byteRegion = byteData + byteOffset;
        auto* destination = intoPrimitive ? values : byteRegion;
        const auto* source = intoPrimitive ? byteRegion : values;
        if (swap && width > 1) {
            for (jint offset = 0; offset < count; offset += width) {
                std::reverse_copy(source + offset, source + offset + width, destination + offset);
            }
        } else {
            std::memmove(destination, source, static_cast<size_t>(count));
        }
        env->ReleasePrimitiveArrayCritical(primitiveArray, primitiveData, intoPrimitive ? 0 : JNI_ABORT);
    }
    env->ReleaseByteArrayElements(bytes, byteData, intoPrimitive ? JNI_ABORT : 0);
}

void GuestBulkGet(JNIEnv* env, jclass, jobject destination, jint destinationOffset, jint count,
                  jbyteArray bytes, jint srcOffset, jint width, jboolean swap)
{
    CopyGuestArray(env, destination, destinationOffset, count, bytes, srcOffset, width, swap, true);
}

void GuestBulkPut(JNIEnv* env, jclass, jbyteArray bytes, jint destOffset, jint count,
                  jobject source, jint sourceOffset, jint width, jboolean swap)
{
    CopyGuestArray(env, source, sourceOffset, count, bytes, destOffset, width, swap, false);
}

jbyte GuestPeekByte(JNIEnv*, jclass, jlong address)
{
    return *reinterpret_cast<const jbyte*>(static_cast<uintptr_t>(address));
}

void GuestPokeByte(JNIEnv*, jclass, jlong address, jbyte value)
{
    *reinterpret_cast<jbyte*>(static_cast<uintptr_t>(address)) = value;
}

template<typename T> T GuestPeek(JNIEnv*, jclass, jlong address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), sizeof(value));
    return value;
}
template<typename T> void GuestPoke(JNIEnv*, jclass, jlong address, T value) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), &value, sizeof(value));
}
template<size_t Width, bool Read> void GuestMemoryArray(JNIEnv* env, jclass, jlong address, jarray array,
                                                     jint offset, jint count, jboolean swap) {
    if (!array || offset < 0 || count < 0 || offset > env->GetArrayLength(array) - count) {
        ThrowByName(env, "java/lang/IndexOutOfBoundsException", "Invalid guest direct memory array range");
        return;
    }
    auto* bytes = static_cast<uint8_t*>(env->GetPrimitiveArrayCritical(array, nullptr));
    if (!bytes) return;
    auto* memory = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(address));
    auto* begin = bytes + size_t(offset) * Width;
    auto* destination = Read ? begin : memory;
    const auto* source = Read ? memory : begin;
    if (!swap || Width == 1) std::memmove(destination, source, size_t(count) * Width);
    else for (int i = 0; i < count; ++i) {
        uint8_t item[Width];
        std::memcpy(item, source + size_t(i) * Width, Width);
        std::reverse_copy(item, item + Width, destination + size_t(i) * Width);
    }
    env->ReleasePrimitiveArrayCritical(array, bytes, Read ? 0 : JNI_ABORT);
}
template<bool Read> void GuestMemoryBytes(JNIEnv* env, jclass type, jlong address, jbyteArray array, jint offset, jint count) {
    GuestMemoryArray<1, Read>(env,type,address,array,offset,count,JNI_FALSE);
}

bool RegisterGuestMemory(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"unsafeBulkGet", "(Ljava/lang/Object;II[BIIZ)V", reinterpret_cast<void*>(GuestBulkGet)},
        {"unsafeBulkPut", "([BIILjava/lang/Object;IIZ)V", reinterpret_cast<void*>(GuestBulkPut)},
        {"peekByte", "(J)B", reinterpret_cast<void*>(GuestPeekByte)},
        {"pokeByte", "(JB)V", reinterpret_cast<void*>(GuestPokeByte)},
        {"peekIntNative", "(J)I", reinterpret_cast<void*>(GuestPeek<jint>)},
        {"peekLongNative", "(J)J", reinterpret_cast<void*>(GuestPeek<jlong>)},
        {"peekShortNative", "(J)S", reinterpret_cast<void*>(GuestPeek<jshort>)},
        {"pokeIntNative", "(JI)V", reinterpret_cast<void*>(GuestPoke<jint>)},
        {"pokeLongNative", "(JJ)V", reinterpret_cast<void*>(GuestPoke<jlong>)},
        {"pokeShortNative", "(JS)V", reinterpret_cast<void*>(GuestPoke<jshort>)},
        {"peekByteArray", "(J[BII)V", reinterpret_cast<void*>(GuestMemoryBytes<true>)},
        {"pokeByteArray", "(J[BII)V", reinterpret_cast<void*>(GuestMemoryBytes<false>)},
        {"peekCharArray", "(J[CIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<2,true>)},
        {"peekShortArray", "(J[SIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<2,true>)},
        {"peekIntArray", "(J[IIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<4,true>)},
        {"peekFloatArray", "(J[FIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<4,true>)},
        {"peekLongArray", "(J[JIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<8,true>)},
        {"peekDoubleArray", "(J[DIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<8,true>)},
        {"pokeCharArray", "(J[CIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<2,false>)},
        {"pokeShortArray", "(J[SIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<2,false>)},
        {"pokeIntArray", "(J[IIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<4,false>)},
        {"pokeFloatArray", "(J[FIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<4,false>)},
        {"pokeLongArray", "(J[JIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<8,false>)},
        {"pokeDoubleArray", "(J[DIIZ)V", reinterpret_cast<void*>(GuestMemoryArray<8,false>)},
    };
    jclass type = env->FindClass("libcore/io/Memory");
    if (!type) return false;
    const jint status = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0]));
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}

jobject AllocateGuestInstance(JNIEnv* env, jobject, jclass type)
{
    if (!type) {
        ThrowByName(env, "java/lang/NullPointerException", "Missing class");
        return nullptr;
    }
    jclass classType = env->GetObjectClass(type);
    const jmethodID modifiers = env->GetMethodID(classType, "getModifiers", "()I");
    const jmethodID isArray = env->GetMethodID(classType, "isArray", "()Z");
    const jmethodID isPrimitive = env->GetMethodID(classType, "isPrimitive", "()Z");
    if (!modifiers || !isArray || !isPrimitive) return nullptr;
    const jint flags = env->CallIntMethod(type, modifiers);
    if (env->ExceptionCheck()) return nullptr;
    constexpr jint AbstractOrInterface = 0x0400 | 0x0200;
    if ((flags & AbstractOrInterface) || env->CallBooleanMethod(type, isArray)
            || env->CallBooleanMethod(type, isPrimitive)) {
        ThrowByName(env, "java/lang/InstantiationException", "Class cannot be instantiated");
        return nullptr;
    }
    return env->ExceptionCheck() ? nullptr : env->AllocObject(type);
}

void AuditDamoclesCertificate(JNIEnv* env, jclass, jbyteArray certificate)
{
    // Run this control after the original JNI_OnLoad has returned.
    if (!certificate) return;
    const jsize size = env->GetArrayLength(certificate);
    if (size <= 0 || size > 16384) {
        std::printf("CLOUD: DAMOCLES_CERT_CONTROL status=invalid_certificate_length\n");
        return;
    }
    std::vector<jbyte> bytes(static_cast<size_t>(size));
    env->GetByteArrayRegion(certificate, 0, size, bytes.data());
    if (env->ExceptionCheck()) return;

    void* library = dlopen("libdamocles.so", RTLD_NOW | RTLD_NOLOAD);
    if (!library) {
        std::printf("CLOUD: DAMOCLES_CERT_CONTROL status=mapped_library_unavailable\n");
        return;
    }
    using Digest = void (*)(const void*, size_t, unsigned char*);
    using Overseas = bool (*)();
    using Fingerprint = const char* (*)();
    const auto digest = reinterpret_cast<Digest>(dlsym(library, "md5_digest"));
    const auto overseas = reinterpret_cast<Overseas>(dlsym(library, "_Z9isOverseav"));
    const auto release = reinterpret_cast<Fingerprint>(dlsym(library, "_Z10getSignRelv"));
    const auto published = reinterpret_cast<Fingerprint>(dlsym(library, "_Z17getPublishCertMd5v"));
    if (!digest || !overseas || !release || !published) {
        std::printf("CLOUD: DAMOCLES_CERT_CONTROL status=missing_export\n");
        dlclose(library);
        return;
    }
    const bool usePublished = overseas();
    const char* expected = usePublished ? published() : release();
    std::array<unsigned char, 16> hash{};
    digest(bytes.data(), bytes.size(), hash.data());
    std::array<char, 32> hex{};
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < hash.size(); ++i) {
        hex[i * 2] = digits[hash[i] >> 4];
        hex[i * 2 + 1] = digits[hash[i] & 15];
    }
    const bool match = expected && strnlen(expected, hex.size() + 1) == hex.size() &&
        std::memcmp(hex.data(), expected, hex.size()) == 0;
    std::printf("CLOUD: DAMOCLES_CERT_CONTROL status=%s certBytes=%d profile=%s\n",
                match ? "match" : "mismatch", size, usePublished ? "published" : "release");
    dlclose(library);
}

bool RegisterDamoclesCertificateAudit(JNIEnv* env)
{
    const JNINativeMethod method{
        "auditDamoclesCertificate", "([B)V", reinterpret_cast<void*>(AuditDamoclesCertificate),
    };
    jclass type = env->FindClass("org/example/frameworkprobe/CloudStartupDiagnostic");
    if (!type) return false;
    const jint status = env->RegisterNatives(type, &method, 1);
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}

bool RegisterGuestLibrary(JNIEnv* env, const char* name, const char* registration)
{
    void* library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        std::fprintf(stderr, "CLOUD_NATIVE_LOAD failed %s: %s\n", name, dlerror());
        return false;
    }
    using Register = jint (*)(JNIEnv*);
    const auto bind = reinterpret_cast<Register>(dlsym(library, registration));
    return bind && bind(env) == JNI_OK;
}

jint UpdateGuestCrc(JNIEnv*, jclass, jint crc, jint input)
{
    const Bytef byte = static_cast<Bytef>(input);
    return static_cast<jint>(crc32(static_cast<uint32_t>(crc), &byte, 1));
}

jint UpdateGuestCrcBytes(JNIEnv* env, jclass, jint crc, jbyteArray bytes, jint offset, jint count)
{
    if (!bytes || offset < 0 || count < 0 || offset > env->GetArrayLength(bytes) - count) {
        env->ThrowNew(env->FindClass("java/lang/IndexOutOfBoundsException"), "CRC32 array range");
        return crc;
    }
    if (count == 0) return crc;
    const auto* data = static_cast<const Bytef*>(env->GetPrimitiveArrayCritical(bytes, nullptr));
    if (!data) return crc;
    jint value = static_cast<jint>(crc32(static_cast<uint32_t>(crc), data + offset, count));
    env->ReleasePrimitiveArrayCritical(bytes, const_cast<Bytef*>(data), JNI_ABORT);
    return value;
}

jint UpdateGuestCrcBuffer(JNIEnv* env, jclass, jint crc, jlong address, jint offset, jint count)
{
    if (offset < 0 || count < 0 || (!address && count)) {
        env->ThrowNew(env->FindClass("java/lang/IndexOutOfBoundsException"), "CRC32 buffer range");
        return crc;
    }
    if (!count) return crc;
    return static_cast<jint>(crc32(static_cast<uint32_t>(crc), reinterpret_cast<const Bytef*>(address) + offset, count));
}

jobjectArray GuestProcessEnvironment(JNIEnv* env, jclass)
{
    const char* names[] = {"ANDROID_ROOT", "ANDROID_ART_ROOT", "ANDROID_DATA", "ANDROID_I18N_ROOT",
                           "ANDROID_STORAGE", "EXTERNAL_STORAGE", "TMPDIR", "LANG", "TZ", "BOOTCLASSPATH"};
    std::vector<std::string> entries;
    for (const auto* name : names) {
        if (const char* value = std::getenv(name)) {
            entries.emplace_back(name);
            entries.emplace_back(value);
        }
    }
    jclass bytes = env->FindClass("[B");
    if (!bytes) return nullptr;
    jobjectArray result = env->NewObjectArray(entries.size(), bytes, nullptr);
    if (!result) return nullptr;
    for (size_t i = 0; i < entries.size(); ++i) {
        jbyteArray part = env->NewByteArray(entries[i].size());
        if (!part) return nullptr;
        env->SetByteArrayRegion(part, 0, entries[i].size(), reinterpret_cast<const jbyte*>(entries[i].data()));
        env->SetObjectArrayElement(result, i, part);
        env->DeleteLocalRef(part);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}

bool RegisterGuestCoreUtilities(JNIEnv* env)
{
    JNINativeMethod crc[] = {
        {"update", "(II)I", reinterpret_cast<void*>(UpdateGuestCrc)},
        {"updateBytes", "(I[BII)I", reinterpret_cast<void*>(UpdateGuestCrcBytes)},
        {"updateByteBuffer", "(IJII)I", reinterpret_cast<void*>(UpdateGuestCrcBuffer)},
    };
    jclass type = env->FindClass("java/util/zip/CRC32");
    if (!type || env->RegisterNatives(type, crc, sizeof(crc) / sizeof(crc[0])) != JNI_OK) return false;
    env->DeleteLocalRef(type);
    JNINativeMethod environment[] = {{"environ", "()[[B", reinterpret_cast<void*>(GuestProcessEnvironment)}};
    type = env->FindClass("java/lang/ProcessEnvironment");
    if (!type || env->RegisterNatives(type, environment, 1) != JNI_OK) return false;
    env->DeleteLocalRef(type);
    return !env->ExceptionCheck();
}

bool RegisterGuestUnsafe(JNIEnv* env)
{
    const JNINativeMethod method{
        "allocateInstance", "(Ljava/lang/Class;)Ljava/lang/Object;", reinterpret_cast<void*>(AllocateGuestInstance),
    };
    jclass type = env->FindClass("sun/misc/Unsafe");
    if (!type) return false;
    const jint status = env->RegisterNatives(type, &method, 1);
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}

struct sigaction previousGuestSegv {};
volatile sig_atomic_t guestFaultLogged = 0;

char* PutGuestHex(char* out, uintptr_t value)
{
    static constexpr char digits[] = "0123456789abcdef";
    *out++ = '0';
    *out++ = 'x';
    for (int bit = sizeof(value) * 8 - 4; bit >= 0; bit -= 4) {
        *out++ = digits[(value >> bit) & 15];
    }
    return out;
}

uintptr_t ReadGuestHex(const char*& p, const char* end)
{
    uintptr_t value = 0;
    while (p < end) {
        unsigned digit;
        if (*p >= '0' && *p <= '9') digit = *p - '0';
        else if (*p >= 'a' && *p <= 'f') digit = *p - 'a' + 10;
        else break;
        value = (value << 4) | digit;
        ++p;
    }
    return value;
}

void LogGuestFaultMapping(uintptr_t pc)
{
    const int maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps < 0) return;
    char chunk[2048];
    char line[700];
    size_t length = 0;
    ssize_t count;
    while ((count = read(maps, chunk, sizeof(chunk))) > 0) {
        for (ssize_t i = 0; i < count; ++i) {
            const char c = chunk[i];
            if (c != '\n') {
                if (length < sizeof(line)) line[length++] = c;
                continue;
            }
            const char* at = line;
            const char* end = line + length;
            const auto start = ReadGuestHex(at, end);
            if (at < end && *at == '-') {
                ++at;
                const auto stop = ReadGuestHex(at, end);
                if (pc >= start && pc < stop) {
                    constexpr char marker[] = "CLOUD_NATIVE_MAP ";
                    const auto ignored1 = write(STDERR_FILENO, marker, sizeof(marker) - 1);
                    const auto ignored2 = write(STDERR_FILENO, line, length);
                    const auto ignored3 = write(STDERR_FILENO, "\n", 1);
                    (void)ignored1; (void)ignored2; (void)ignored3;
                    close(maps);
                    return;
                }
            }
            length = 0;
        }
    }
    close(maps);
}

void RecordGuestSegv(int signalNumber, siginfo_t* details, void* uc)
{
    const auto pc = static_cast<ucontext_t*>(uc)->uc_mcontext.pc;
    const auto lr = static_cast<ucontext_t*>(uc)->uc_mcontext.regs[30];
    const auto address = reinterpret_cast<uintptr_t>(details->si_addr);
    if (guestFaultLogged > 2) _exit(128 + signalNumber);
    guestFaultLogged = guestFaultLogged + 1;
    char message[140] = "CLOUD_NATIVE_FAULT pc=";
    auto* out = PutGuestHex(message + sizeof("CLOUD_NATIVE_FAULT pc=") - 1, pc);
    *out++ = ' ';
    out = PutGuestHex(out, address);
    *out++ = ' ';
    out = PutGuestHex(out, lr);
    *out++ = '\n';
    const auto ignored = write(STDERR_FILENO, message, out - message);
    (void)ignored;
    LogGuestFaultMapping(pc);
    LogGuestFaultMapping(lr);
    if ((previousGuestSegv.sa_flags & SA_SIGINFO) != 0 && previousGuestSegv.sa_sigaction) {
        previousGuestSegv.sa_sigaction(signalNumber, details, uc);
    } else if (previousGuestSegv.sa_handler != SIG_DFL && previousGuestSegv.sa_handler != SIG_IGN) {
        previousGuestSegv.sa_handler(signalNumber);
    } else {
        _exit(128 + signalNumber);
    }
}


void InstallGuestFaultLogging()
{
    struct sigaction observe {};
    sigemptyset(&observe.sa_mask);
    observe.sa_sigaction = RecordGuestSegv;
    observe.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &observe, &previousGuestSegv);
}

void RunProbe(NativeChildProcess_Args args, const Probe& probe)
{
    const char* tag = probe.tag;
    const std::string root = args.entryParams ? args.entryParams : "";
    if (root.rfind("/data/storage/", 0) != 0 || root.find("..") != std::string::npos) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_SANDBOX_PATH_INVALID");
        return;
    }
    const std::string logStem = root + "/" + probe.logName;
    const std::string stdoutPath = logStem + "-output.log";
    const std::string stderrPath = logStem + "-errors.log";
    if (!std::freopen(stdoutPath.c_str(), "w", stdout) ||
        !std::freopen(stderrPath.c_str(), "w", stderr)) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_LOG_OPEN_FAILED");
        return;
    }

    void* art = dlopen("liba2ohart.so", RTLD_NOW | RTLD_LOCAL);
    if (!art) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_LOAD_FAILED %{public}s", dlerror());
        return;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "ART_LIBRARY_LOADED");
    const auto create = reinterpret_cast<CreateJavaVm>(dlsym(art, "JNI_CreateJavaVM"));
    if (!create) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_VM_ENTRY_MISSING");
        return;
    }
    Dl_info location{};
    if (!dladdr(reinterpret_cast<void*>(&RunProbe), &location) || !location.dli_fname) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_RUNNER_LOCATION_MISSING");
        return;
    }
    const std::string filename(location.dli_fname);
    const auto slash = filename.find_last_of('/');
    if (slash == std::string::npos) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "ART_RUNNER_LIBRARY_DIR_MISSING");
        return;
    }
    const std::string nativeDir = filename.substr(0, slash);
    setenv("ANDROID_ROOT", root.c_str(), 1);
    setenv("ANDROID_ART_ROOT", root.c_str(), 1);
    setenv("ANDROID_I18N_ROOT", root.c_str(), 1);
    setenv("ANDROID_DATA", root.c_str(), 1);
    mkdir((root + "/dalvik-cache").c_str(), 0700);
    mkdir((root + "/dalvik-cache/arm64").c_str(), 0700);

    static constexpr std::array<const char*, 6> bootJars{{
        "core-oj.jar", "core-libart.jar", "core-icu4j.jar", "okhttp.jar",
        "bouncycastle.jar", "apache-xml.jar"
    }};
    std::string bootClasspath = "-Xbootclasspath";
    for (const char* jar : bootJars) {
        bootClasspath += ":" + root + "/" + jar;
    }
    if (probe.framework) {
        static constexpr std::array<const char*, 14> frameworkJars{{
            "framework.jar",
            "ext.jar",
            "telephony-common.jar",
            "voip-common.jar",
            "ims-common.jar",
            "framework-atb-backward-compatibility.jar",
            "conscrypt.jar",
            "updatable-media.jar",
            "framework-mediaprovider.jar",
            "framework-statsd.jar",
            "framework-permission.jar",
            "framework-sdkextensions.jar",
            "framework-wifi.jar",
            "framework-tethering.jar",
        }};
        for (const char* jar : frameworkJars) {
            bootClasspath += ":" + root + "/" + jar;
        }
    }
    const std::string fixture = root + "/" + probe.file;
    std::array<std::string, 6> optionText{{
        bootClasspath,
        "-classpath",
        probe.framework ? fixture + ":" + root + "/resource-audit.dex" : fixture,
        "-Djava.library.path=" + nativeDir,
        "-Xint",
        "-Xusejit:false"
    }};
    std::array<JavaVMOption, optionText.size()> options{};
    for (std::size_t i = 0; i < options.size(); ++i) {
        options[i].optionString = optionText[i].data();
    }

    JavaVMInitArgs configuration{JNI_VERSION_1_6, static_cast<jint>(options.size()), options.data(), JNI_FALSE};
    JavaVM* vm = nullptr;
    JNIEnv* env = nullptr;
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "ART_CREATE_VM_BEGIN");
    const jint rc = create(&vm, &env, &configuration);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "ART_CREATE_VM result=%{public}d", rc);
    if (rc != JNI_OK || !env) {
        return;
    }
    if (probe.framework) {
        if (!RegisterFrameworkQueue(env)) {
            env->ExceptionDescribe();
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "FRAMEWORK_QUEUE_REGISTRATION_FAILED");
            return;
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "FRAMEWORK_QUEUE_BRIDGE_READY");
        if (!RegisterFrameworkLog(env)) {
            env->ExceptionDescribe();
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "FRAMEWORK_LOG_REGISTRATION_FAILED");
            return;
        }
    }
    if (probe.framework) {
        using RegisterResources = bool (*)(JNIEnv*, const char*);
        void* resources = dlopen("liba2ohresources.so", RTLD_NOW | RTLD_LOCAL);
        if (!resources) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "RESOURCE_LIBRARY_FAILED %{public}s", dlerror());
            return;
        }
        const auto registerResources = reinterpret_cast<RegisterResources>(
            dlsym(resources, "RegisterFrameworkResources"));
        if (!registerResources || !registerResources(env, root.c_str())) {
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
            }
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "RESOURCE_REGISTRATION_FAILED");
            return;
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "RESOURCE_NATIVE_BRIDGE_READY");
        if (&probe == &CloudProbe) {
            using PrepareNative = int (*)(const char*);
            const auto prepare = reinterpret_cast<PrepareNative>(dlsym(resources, "PrepareCloudNativeLibraries"));
            const int count = prepare ? prepare(root.c_str()) : -1;
            if (count <= 0) {
                OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "CLOUD_NATIVE_EXTRACTION_FAILED");
                return;
            }
            OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "CLOUD_NATIVE_LIBRARIES_READY count=%{public}d", count);
        }
        if (!RegisterFrameworkBinder(env)) {
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
            }
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "FRAMEWORK_BINDER_REGISTRATION_FAILED");
            return;
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "FRAMEWORK_BINDER_BRIDGE_READY");
        if (!RegisterFrameworkParcel(env)) {
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
            }
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "FRAMEWORK_PARCEL_REGISTRATION_FAILED");
            return;
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "FRAMEWORK_PARCEL_BRIDGE_READY");
        if (!RegisterGuestMemory(env) || !RegisterGuestProcess(env) || !RegisterGuestLinux(env) || !RegisterGuestSockets(env)) {
            env->ExceptionDescribe();
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "GUEST_MEMORY_REGISTRATION_FAILED");
            return;
        }
    }
    if (&probe == &CloudProbe && (!RegisterGuestRendererPolicy(env) || !RegisterGuestClassLoader(env) || !RegisterGuestIme(env) || !RegisterGuestLibrary(env, "liba2ohbn.so", "RegisterGuestNativeBN") || !RegisterGuestLibrary(env, "liba2ohsqlite.so", "RegisterGuestSQLite") || !RegisterGuestUnsafe(env) || !RegisterGuestKeyStore(env) || !RegisterDamoclesCertificateAudit(env))) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
        }
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "CLOUD_STARTUP_REGISTRATION_FAILED");
        return;
    }
    if (probe.framework) {
        if (!RegisterGuestAudio(env) || !RegisterGuestDisplay(env) || !RegisterGuestCoreUtilities(env) || !RegisterGuestEventLog(env) || !RegisterGuestPropertyCallbacks(env) || !RegisterGuestFonts(env) || !RegisterGuestMotionEvents(env) || !RegisterGuestVectorGraphics(env) || !RegisterGuestRenderNode(env) || !RegisterGuestTextLayout(env)) {
            env->ExceptionDescribe();
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "GUEST_VECTOR_GRAPHICS_REGISTRATION_FAILED");
            return;
        }
        if (&probe == &CloudProbe) InstallGuestFaultLogging();
    }
    const std::string argument = probe.framework ? fixture : nativeDir + "/libdexjni_probe.so";
    std::atomic<bool> running{true};
    std::thread liveLog;
    bool livePassed = false;
    if (&probe == &CloudProbe) {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        liveLog = std::thread([&] {
            std::ifstream input(stdoutPath);
            // Forward lifecycle milestones only. SDK output and exception
            // messages can contain account-specific data.
            auto progress = [&](const std::string& line) {
                if (line.rfind(probe.completion, 0) == 0) livePassed = true;
                if (line.rfind("CLOUD: ACTIVITY_ONRESUME_PASS ", 0) == 0 ||
                    line.rfind("CLOUD: APK_APPLICATION_ONCREATE_PASS ", 0) == 0 ||
                    line.rfind("CLOUD: NETWORK_TLS_AUDIT_PASS ", 0) == 0 ||
                    line.rfind("CLOUD: AUTOFILL_DISABLED_PASS ", 0) == 0 ||
                    line.rfind("CLOUD: GUEST_STARTUP_AUDITS_COMPLETE", 0) == 0 ||
                    line.rfind("CLOUD: DIAGNOSTIC_COMPLETE", 0) == 0) {
                    OH_LOG_Print(LOG_APP, LOG_INFO, 0, tag, "%{public}s", line.c_str());
                }
            };
            do {
                input.clear();
                for (std::string line; std::getline(input, line);) progress(line);
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            } while (running.load());
            input.clear();
            for (std::string line; std::getline(input, line);) progress(line);
        });
    }
    bool vsyncPassed = true;
    bool videoPassed = true;
    if (&probe == &FrameworkProbe) {
        AuditCloudLibraries(tag);
        vsyncPassed = AuditNdkVsync();
        OH_LOG_Print(LOG_APP, vsyncPassed ? LOG_INFO : LOG_ERROR, 0, tag, "%{public}s",
                     vsyncPassed ? "NDK_VSYNC_AUDIT_PASS" : "NDK_VSYNC_AUDIT_FAILED");
    }
    if (&probe == &FrameworkProbe) {
        const bool overlayPassed = AuditVideoOverlay();
        OH_LOG_Print(LOG_APP, overlayPassed ? LOG_INFO : LOG_ERROR, 0, tag, "%{public}s",
                     overlayPassed ? "DIRECT_UI_AUDIT_PASS" : "DIRECT_UI_AUDIT_FAILED");
        const bool bufferPassed = AuditGuestVideoSurface();
        videoPassed = overlayPassed && bufferPassed;
        OH_LOG_Print(LOG_APP, bufferPassed ? LOG_INFO : LOG_ERROR, 0, tag, "%{public}s",
                     bufferPassed ? "VIDEO_BUFFER_AUDIT_PASS" : "VIDEO_BUFFER_AUDIT_FAILED");
    }
    const bool mainReturned = RunJavaMain(env, probe.mainClass, argument);
    std::fflush(stdout);
    std::fflush(stderr);
    if (probe.framework && &probe != &CloudProbe) {
        LogRuntimeErrors(stderrPath, tag);
    }
    running = false;
    if (liveLog.joinable()) liveLog.join();
    const bool passed = &probe == &CloudProbe ? livePassed : ReadSampleResult(stdoutPath, probe);
    if (!mainReturned || !passed || !vsyncPassed || !videoPassed) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, tag, "TEST_COMPLETION_NOT_CONFIRMED");
    }
}
}  // namespace

extern "C" __attribute__((visibility("default"))) void RunA2ohProbe(NativeChildProcess_Args args)
{
    RunProbe(args, JniProbe);
}

extern "C" __attribute__((visibility("default"))) void RunFrameworkProbe(NativeChildProcess_Args args)
{
    RunProbe(args, FrameworkProbe);
}

extern "C" __attribute__((visibility("default"))) void RunBinderTransactionServer(NativeChildProcess_Args args)
{
    RunProbe(args, BinderServer);
}

extern "C" __attribute__((visibility("default"))) void RunCloudStartupDiagnostic(NativeChildProcess_Args args)
{
    RunProbe(args, CloudProbe);
}

#include <IPCKit/ipc_cremote_object.h>
#include <IPCKit/ipc_cparcel.h>
#include <condition_variable>
#include <native_window/external_window.h>

void InstallCloudWindow(OHNativeWindow* window);
namespace {
std::mutex transferMutex;
std::condition_variable transferred;
std::string guestDir;
OHNativeWindow* directWindow = nullptr;
int ReceiveWindow(uint32_t code, const OHIPCParcel* input, OHIPCParcel* reply, void*) {
    if (code != 1) return -1;
    const char* dir = OH_IPCParcel_ReadString(input);
    if (!dir || std::string(dir).rfind("/data/storage/",0)!=0 || strstr(dir,"..")) return -2;
    std::lock_guard<std::mutex> guard(transferMutex);
    if (directWindow) return -3;
    auto* data=const_cast<OHIPCParcel*>(input);
    int status=OH_NativeWindow_ReadFromParcel(data,&directWindow);
    OH_LOG_Print(LOG_APP,LOG_INFO,0,"StreamProbe","CLOUD_WINDOW_IMPORT rc=%{public}d",status);
    if (status || !directWindow) return -4;
    guestDir=dir;
    OH_IPCParcel_WriteInt32(reply,getpid());
    transferred.notify_one();
    return 0;
}

}
extern "C" __attribute__((visibility("default"))) OHIPCRemoteStub* NativeChildProcess_OnConnect() {
    return OH_IPCRemoteStub_Create("cloudstream.video",ReceiveWindow,nullptr,nullptr);
}

extern "C" __attribute__((visibility("default"))) void NativeChildProcess_MainProc() {
    std::unique_lock<std::mutex> guard(transferMutex);
    if (!transferred.wait_for(guard,std::chrono::seconds(12),[]{return directWindow!=nullptr;})) return;
    guard.unlock();
    NativeChildProcess_Args args{};
    args.entryParams = guestDir.data();
    InstallCloudWindow(directWindow);
    RunProbe(args, CloudProbe);
    InstallCloudWindow(nullptr);
    OH_NativeWindow_DestroyNativeWindow(directWindow);
}
