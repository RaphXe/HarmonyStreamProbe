#include "framework_parcel.h"

#include <cstdint>
#include <mutex>
#include <new>

namespace {

struct LocalBinderHolder {
    explicit LocalBinderHolder(JavaVM* vm) : vm(vm) {}

    JavaVM* const vm;
    std::mutex mutex;
    jobject extension = nullptr;
};

jfieldID holderField = nullptr;
jobject contextBinder = nullptr;

jlong AllocateHolder(JNIEnv* env, jclass)
{
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) {
        return 0;
    }
    auto* holder = new (std::nothrow) LocalBinderHolder(vm);
    if (!holder) {
        jclass error = env->FindClass("java/lang/OutOfMemoryError");
        if (error) {
            env->ThrowNew(error, "Could not allocate local Binder holder");
            env->DeleteLocalRef(error);
        }
    }
    return static_cast<jlong>(reinterpret_cast<intptr_t>(holder));
}

void FreeHolder(void* address)
{
    auto* holder = static_cast<LocalBinderHolder*>(address);
    if (holder->extension) {
        // NativeAllocationRegistry calls the finalizer from an attached Java thread.
        JNIEnv* env = nullptr;
        if (holder->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
            env->DeleteGlobalRef(holder->extension);
        }
    }
    delete holder;
}

jlong GetFinalizer(JNIEnv*, jclass)
{
    return static_cast<jlong>(reinterpret_cast<intptr_t>(&FreeHolder));
}

LocalBinderHolder* GetHolder(JNIEnv* env, jobject self)
{
    return reinterpret_cast<LocalBinderHolder*>(
        static_cast<intptr_t>(env->GetLongField(self, holderField)));
}

jobject GetExtension(JNIEnv* env, jobject self)
{
    auto* holder = GetHolder(env, self);
    std::lock_guard lock(holder->mutex);
    return holder->extension ? env->NewLocalRef(holder->extension) : nullptr;
}

void SetExtension(JNIEnv* env, jobject self, jobject extension)
{
    jobject reference = extension ? env->NewGlobalRef(extension) : nullptr;
    if (extension && !reference) {
        return;
    }
    auto* holder = GetHolder(env, self);
    std::lock_guard lock(holder->mutex);
    if (holder->extension) {
        env->DeleteGlobalRef(holder->extension);
    }
    holder->extension = reference;
}

jobject GetContextObject(JNIEnv* env, jclass)
{
    return contextBinder ? env->NewLocalRef(contextBinder) : nullptr;
}

void FlushPendingCommands(JNIEnv*, jclass)
{
    // Local calls run immediately and socket transactions write before returning.
}

}  // namespace

bool RegisterFrameworkBinder(JNIEnv* env)
{
    const JNINativeMethod binderMethods[] = {
        {"getNativeBBinderHolder", "()J", reinterpret_cast<void*>(AllocateHolder)},
        {"flushPendingCommands", "()V", reinterpret_cast<void*>(FlushPendingCommands)},
        {"getNativeFinalizer", "()J", reinterpret_cast<void*>(GetFinalizer)},
        {"getExtension", "()Landroid/os/IBinder;", reinterpret_cast<void*>(GetExtension)},
        {"setExtension", "(Landroid/os/IBinder;)V", reinterpret_cast<void*>(SetExtension)},
    };
    jclass binder = env->FindClass("android/os/Binder");
    if (!binder || env->RegisterNatives(binder, binderMethods, sizeof(binderMethods) / sizeof(binderMethods[0])) != JNI_OK) {
        return false;
    }
    holderField = env->GetFieldID(binder, "mObject", "J");
    const bool transactions = holderField && RegisterFrameworkBinderTransactions(env, binder);
    env->DeleteLocalRef(binder);
    if (!transactions) {
        return false;
    }

    const JNINativeMethod internalMethods[] = {
        {"getContextObject", "()Landroid/os/IBinder;", reinterpret_cast<void*>(GetContextObject)},
    };
    jclass internal = env->FindClass("com/android/internal/os/BinderInternal");
    if (!internal || env->RegisterNatives(internal, internalMethods, 1) != JNI_OK) {
        return false;
    }
    env->DeleteLocalRef(internal);

    jclass registry = env->FindClass("org/example/frameworkprobe/GuestServiceRegistry");
    if (!registry) {
        return false;
    }
    jmethodID create = env->GetStaticMethodID(registry, "createContextBinder", "()Landroid/os/IBinder;");
    if (!create) {
        return false;
    }
    jobject endpoint = env->CallStaticObjectMethod(registry, create);
    if (env->ExceptionCheck() || !endpoint) {
        return false;
    }
    contextBinder = env->NewGlobalRef(endpoint);
    env->DeleteLocalRef(endpoint);
    env->DeleteLocalRef(registry);
    return contextBinder != nullptr;
}

