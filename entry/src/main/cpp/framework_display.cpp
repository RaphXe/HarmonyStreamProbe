#include "jni.h"
#include "framework_graphics.h"
#include <cstdio>
#include <native_vsync/native_vsync.h>
#include <window_manager/oh_display_manager.h>

#include <cstdint>
#include <memory>

namespace {

JavaVM* vm = nullptr;
jclass serviceClass = nullptr;
jmethodID createReceiver = nullptr;
jmethodID requestFrame = nullptr;
jmethodID disposeReceiver = nullptr;
jmethodID onHostVsync = nullptr;

jintArray ReadHostDisplay(JNIEnv* env, jclass)
{
    int32_t width = 0, height = 0, dpi = 0;
    uint32_t hz = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayWidth(&width) ||
        OH_NativeDisplayManager_GetDefaultDisplayHeight(&height) ||
        OH_NativeDisplayManager_GetDefaultDisplayRefreshRate(&hz) ||
        OH_NativeDisplayManager_GetDefaultDisplayDensityDpi(&dpi) ||
        width <= 0 || height <= 0 || hz == 0 || dpi <= 0) {
        return nullptr;
    }
    const jint data[]{width, height, static_cast<jint>(hz), dpi};
    jintArray result = env->NewIntArray(4);
    if (result) env->SetIntArrayRegion(result, 0, 4, data);
    return result;
}

struct GuestVsync {
    OH_NativeVSync* receiver;
    int lastHint = 0;
    ~GuestVsync() { OH_NativeVSync_Destroy(receiver); }
};

jlong CreateHostVsync(JNIEnv*, jclass)
{
    constexpr char name[] = "a2oh-guest-display";
    auto* receiver = OH_NativeVSync_Create(name, sizeof(name) - 1);
    return receiver ? reinterpret_cast<intptr_t>(new GuestVsync{receiver}) : 0;
}

void OnHostVsync(long long timestamp, void* context)
{
    JNIEnv* env = nullptr;
    const auto status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED && vm->AttachCurrentThreadAsDaemon(&env, nullptr) != JNI_OK) return;
    if (!env) return;
    env->CallStaticVoidMethod(serviceClass, onHostVsync, static_cast<jlong>(reinterpret_cast<uintptr_t>(context)),
                              static_cast<jlong>(timestamp));
    if (env->ExceptionCheck()) env->ExceptionDescribe();
    if (status == JNI_EDETACHED) vm->DetachCurrentThread();
}

jboolean RequestHostVsync(JNIEnv*, jclass, jlong handle, jlong id)
{
    auto* host = reinterpret_cast<GuestVsync*>(static_cast<intptr_t>(handle));
    if (!host) return JNI_FALSE;
    // GuestDisplayService serializes requests and permits one pending callback per receiver.
    // A frame rate is a preference. Host rejection must not prevent rendering.
    const int rate = GuestSurfaceRateHint();
    if (rate != host->lastHint) {
        OH_NativeVSync_ExpectedRateRange range{rate, rate, rate};
        const int status = OH_NativeVSync_SetExpectedFrameRateRange(host->receiver, &range);
        host->lastHint = rate;
        std::puts(status == 0 ? "CLOUD: HOST_VSYNC_RATE_ACCEPTED" : "CLOUD: HOST_VSYNC_RATE_DECLINED");
    }
    return OH_NativeVSync_RequestFrame(host->receiver, OnHostVsync,
               reinterpret_cast<void*>(static_cast<uintptr_t>(id))) == 0 ? JNI_TRUE : JNI_FALSE;
}

void DestroyHostVsync(JNIEnv*, jclass, jlong handle)
{
    delete reinterpret_cast<GuestVsync*>(static_cast<intptr_t>(handle));
}

jlong Init(JNIEnv* env, jclass, jobject weak, jobject queue, jint, jint)
{
    return env->CallStaticLongMethod(serviceClass, createReceiver, weak, queue);
}

void Request(JNIEnv* env, jclass, jlong id)
{
    env->CallStaticVoidMethod(serviceClass, requestFrame, id);
}

void Dispose(JNIEnv* env, jclass, jlong id)
{
    env->CallStaticVoidMethod(serviceClass, disposeReceiver, id);
}

struct GuestRgbColorSpace {
    float transfer[7];
    float transformToD50[9];
};

jlong CreateGuestRgb(JNIEnv* env, jclass, jfloat a, jfloat b, jfloat c, jfloat d,
                     jfloat e, jfloat f, jfloat g, jfloatArray transform)
{
    if (!transform || env->GetArrayLength(transform) != 9) {
        if (jclass error = env->FindClass("java/lang/IllegalArgumentException")) {
            env->ThrowNew(error, "Expected the RGB to XYZ D50 matrix");
        }
        return 0;
    }
    auto rgb = std::make_unique<GuestRgbColorSpace>(GuestRgbColorSpace{{a, b, c, d, e, f, g}, {}});
    env->GetFloatArrayRegion(transform, 0, 9, rgb->transformToD50);
    return env->ExceptionCheck() ? 0 : reinterpret_cast<intptr_t>(rgb.release());
}

void FreeGuestRgb(void* handle)
{
    delete static_cast<GuestRgbColorSpace*>(handle);
}

jlong GetGuestRgbFinalizer(JNIEnv*, jclass)
{
    return reinterpret_cast<intptr_t>(&FreeGuestRgb);
}

bool RegisterGuestColorSpace(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"nativeCreate", "(FFFFFFF[F)J", reinterpret_cast<void*>(CreateGuestRgb)},
        {"nativeGetNativeFinalizer", "()J", reinterpret_cast<void*>(GetGuestRgbFinalizer)},
    };
    jclass rgb = env->FindClass("android/graphics/ColorSpace$Rgb");
    return rgb && env->RegisterNatives(rgb, methods, sizeof(methods) / sizeof(methods[0])) == JNI_OK;
}

}  // namespace

bool RegisterGuestDisplay(JNIEnv* env)
{
    if (!RegisterGuestColorSpace(env)) return false;
    jclass service = env->FindClass("org/example/frameworkprobe/GuestDisplayService");
    if (!service || env->GetJavaVM(&vm) != JNI_OK) return false;
    const JNINativeMethod host[] = {
        {"readHostDisplay", "()[I", reinterpret_cast<void*>(ReadHostDisplay)},
        {"createHostVsync", "()J", reinterpret_cast<void*>(CreateHostVsync)},
        {"requestHostVsync", "(JJ)Z", reinterpret_cast<void*>(RequestHostVsync)},
        {"destroyHostVsync", "(J)V", reinterpret_cast<void*>(DestroyHostVsync)},
    };
    if (env->RegisterNatives(service, host, sizeof(host) / sizeof(host[0])) != JNI_OK) return false;
    serviceClass = static_cast<jclass>(env->NewGlobalRef(service));
    createReceiver = env->GetStaticMethodID(service, "createReceiver", "(Ljava/lang/ref/WeakReference;Landroid/os/MessageQueue;)J");
    requestFrame = env->GetStaticMethodID(service, "requestFrame", "(J)V");
    disposeReceiver = env->GetStaticMethodID(service, "disposeReceiver", "(J)V");
    onHostVsync = env->GetStaticMethodID(service, "onHostVsync", "(JJ)V");
    if (!serviceClass || !createReceiver || !requestFrame || !disposeReceiver || !onHostVsync) return false;
    jclass receiver = env->FindClass("android/view/DisplayEventReceiver");
    if (!receiver) return false;
    const JNINativeMethod methods[] = {
        {"nativeInit", "(Ljava/lang/ref/WeakReference;Landroid/os/MessageQueue;II)J", reinterpret_cast<void*>(Init)},
        {"nativeDispose", "(J)V", reinterpret_cast<void*>(Dispose)},
        {"nativeScheduleVsync", "(J)V", reinterpret_cast<void*>(Request)},
    };
    return env->RegisterNatives(receiver, methods, sizeof(methods) / sizeof(methods[0])) == JNI_OK;
}

