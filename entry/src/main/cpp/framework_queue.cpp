#include "jni.h"
#include "guest_looper.h"
#include <hilog/log.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

namespace {

struct Queue {
    Queue(int fd, ALooper* owner) : wakeFd(fd), looper(owner) { ALooper_acquire(looper); }
    ~Queue() { ALooper_release(looper); close(wakeFd); }

    const int wakeFd;
    ALooper* const looper;
    std::atomic<bool> polling{false};
};

void Throw(JNIEnv* env, const char* type, const char* message)
{
    if (jclass exception = env->FindClass(type)) {
        env->ThrowNew(exception, message);
    }
}

Queue* FromHandle(jlong handle)
{
    return reinterpret_cast<Queue*>(static_cast<intptr_t>(handle));
}

jlong Init(JNIEnv* env, jclass)
{
    const int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) {
        Throw(env, "java/lang/IllegalStateException", "Unable to create message queue eventfd");
        return 0;
    }
    auto* looper = ALooper_prepare(0);
    auto* queue = looper ? new (std::nothrow) Queue(fd, looper) : nullptr;
    if (!queue) {
        close(fd);
        Throw(env, "java/lang/OutOfMemoryError", "Unable to allocate message queue");
        return 0;
    }
    return static_cast<jlong>(reinterpret_cast<intptr_t>(queue));
}

void Destroy(JNIEnv*, jclass, jlong handle)
{
    delete FromHandle(handle);
}

void PollOnce(JNIEnv* env, jobject, jlong handle, jint timeoutMillis)
{
    Queue* queue = FromHandle(handle);
    if (!queue) {
        Throw(env, "java/lang/IllegalStateException", "Message queue has been disposed");
        return;
    }
    pollfd wait[] = {{queue->wakeFd, POLLIN, 0}, {GuestLooperFd(queue->looper), POLLIN, 0}};
    queue->polling.store(true);
    const int result = poll(wait, 2, timeoutMillis);
    const int pollError = errno;
    queue->polling.store(false);
    if (result < 0 && pollError != EINTR) {
        Throw(env, "java/lang/IllegalStateException", "Failed to poll message queue");
        return;
    }
    if (result > 0 && (wait[1].revents & POLLIN)) DispatchGuestLooper(queue->looper);
    if (result > 0 && (wait[0].revents & POLLIN)) {
        uint64_t pending;
        ssize_t count;
        do {
            count = read(queue->wakeFd, &pending, sizeof(pending));
        } while (count < 0 && errno == EINTR);
        if (count < 0 && errno != EAGAIN) {
            Throw(env, "java/lang/IllegalStateException", "Failed to drain message queue wake event");
        }
    }
}

void Wake(JNIEnv* env, jclass, jlong handle)
{
    Queue* queue = FromHandle(handle);
    if (!queue) {
        return;
    }
    const uint64_t signal = 1;
    ssize_t count;
    do {
        count = write(queue->wakeFd, &signal, sizeof(signal));
    } while (count < 0 && errno == EINTR);
    if (count < 0 && errno != EAGAIN) {
        Throw(env, "java/lang/IllegalStateException", "Failed to signal message queue");
    }
}

jboolean IsPolling(JNIEnv*, jclass, jlong handle)
{
    Queue* queue = FromHandle(handle);
    return queue && queue->polling.load() ? JNI_TRUE : JNI_FALSE;
}

void SetFdEvents(JNIEnv* env, jclass, jlong, jint, jint events)
{
    if (events != 0) {
        Throw(env, "java/lang/UnsupportedOperationException", "File descriptor listeners require the Android Looper port");
    }
}

jlong ReadClockNanos(clockid_t clock)
{
    timespec stamp{};
    if (clock_gettime(clock, &stamp) != 0) {
        std::abort();
    }
    return static_cast<jlong>(stamp.tv_sec) * 1000000000 + stamp.tv_nsec;
}

// Android 11 declares these entry points as zero-argument @CriticalNative.
jlong UptimeMillis() { return ReadClockNanos(CLOCK_MONOTONIC) / 1000000; }
jlong ElapsedRealtimeNanos() { return ReadClockNanos(CLOCK_BOOTTIME); }
jlong ElapsedRealtime() { return ElapsedRealtimeNanos() / 1000000; }

bool Register(JNIEnv* env, const char* type, const JNINativeMethod* methods, jint count)
{
    jclass target = env->FindClass(type);
    if (!target) {
        return false;
    }
    const jint status = env->RegisterNatives(target, methods, count);
    env->DeleteLocalRef(target);
    return status == JNI_OK && !env->ExceptionCheck();
}

}  // namespace

bool RegisterFrameworkQueue(JNIEnv* env)
{
    const JNINativeMethod queue[] = {
        {"nativeInit", "()J", reinterpret_cast<void*>(Init)},
        {"nativeDestroy", "(J)V", reinterpret_cast<void*>(Destroy)},
        {"nativePollOnce", "(JI)V", reinterpret_cast<void*>(PollOnce)},
        {"nativeWake", "(J)V", reinterpret_cast<void*>(Wake)},
        {"nativeIsPolling", "(J)Z", reinterpret_cast<void*>(IsPolling)},
        {"nativeSetFileDescriptorEvents", "(JII)V", reinterpret_cast<void*>(SetFdEvents)},
    };
    const JNINativeMethod clock[] = {
        {"uptimeMillis", "()J", reinterpret_cast<void*>(UptimeMillis)},
        {"elapsedRealtime", "()J", reinterpret_cast<void*>(ElapsedRealtime)},
        {"elapsedRealtimeNanos", "()J", reinterpret_cast<void*>(ElapsedRealtimeNanos)},
    };
    return Register(env, "android/os/MessageQueue", queue, sizeof(queue) / sizeof(queue[0])) &&
           Register(env, "android/os/SystemClock", clock, sizeof(clock) / sizeof(clock[0]));
}

#include <hilog/log.h>

namespace {

LogLevel HostLevel(jint priority)
{
    switch (priority) {
        case 2:
        case 3: return LOG_DEBUG;
        case 4: return LOG_INFO;
        case 5: return LOG_WARN;
        case 6: return LOG_ERROR;
        case 7: return LOG_FATAL;
        default: return LOG_DEBUG;
    }
}

jboolean IsLoggable(JNIEnv* env, jclass, jstring tag, jint priority)
{
    if (!tag || priority < 2 || priority > 7) {
        return JNI_FALSE;
    }
    const char* name = env->GetStringUTFChars(tag, nullptr);
    if (!name) {
        return JNI_FALSE;
    }
    const bool enabled = OH_LOG_IsLoggable(0, name, HostLevel(priority));
    env->ReleaseStringUTFChars(tag, name);
    return enabled ? JNI_TRUE : JNI_FALSE;
}

jint MaxLogPayload(JNIEnv*, jclass)
{
    // Match Android's Log.printlns framing for app exception messages.
    return 4068;
}

jint PrintLog(JNIEnv* env, jclass, jint, jint priority, jstring tag, jstring message)
{
    if (!message) {
        Throw(env, "java/lang/NullPointerException", "log message is null");
        return -1;
    }
    if (priority < 2 || priority > 7) {
        return -1;
    }
    const char* name = tag ? env->GetStringUTFChars(tag, nullptr) : nullptr;
    if (tag && !name) {
        return -1;
    }
    const char* text = env->GetStringUTFChars(message, nullptr);
    const int written = text ? OH_LOG_Print(LOG_APP, HostLevel(priority), 0,
                                           name ? name : "AndroidFramework", "%{private}s", text) : -1;
    if (text) {
        env->ReleaseStringUTFChars(message, text);
    }
    if (name) {
        env->ReleaseStringUTFChars(tag, name);
    }
    return written;
}

}  // namespace

bool RegisterFrameworkLog(JNIEnv* env)
{
    const JNINativeMethod log[] = {
        {"isLoggable", "(Ljava/lang/String;I)Z", reinterpret_cast<void*>(IsLoggable)},
        {"logger_entry_max_payload_native", "()I", reinterpret_cast<void*>(MaxLogPayload)},
        {"println_native", "(IILjava/lang/String;Ljava/lang/String;)I", reinterpret_cast<void*>(PrintLog)},
    };
    return Register(env, "android/util/Log", log, sizeof(log) / sizeof(log[0]));
}
