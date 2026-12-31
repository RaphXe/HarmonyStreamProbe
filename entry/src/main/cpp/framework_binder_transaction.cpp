#include "framework_parcel.h"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <poll.h>
#include <utility>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

thread_local FrameworkBinderThread frameworkBinderThread;

namespace {

constexpr uint32_t RequestMagic = 0x41324231;
constexpr size_t MaxTransactionSize = 1024 * 1024;
constexpr jint OneWay = 1;
constexpr jint InterfaceTransaction = 0x5f4e5446;  // IBinder.INTERFACE_TRANSACTION
constexpr jint PingTransaction = 0x5f504e47;       // IBinder.PING_TRANSACTION

struct Request {
    uint32_t magic;
    jint code;
    jint flags;
    uint32_t length;
};

enum class ReplyStatus : uint32_t { Unhandled, Handled, DispatchFailure };

struct Reply {
    ReplyStatus status;
    uint32_t length;
};

static_assert(sizeof(Request) == 16 && sizeof(Reply) == 8);

class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { Reset(); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int Fd() const { return fd_; }
    void Reset(int fd = -1)
    {
        if (fd_ >= 0) {
            close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_;
};

struct ProxyConnection {
    Socket socket;
    std::mutex transaction;
};

jclass proxyClass = nullptr;
jclass strictModeClass = nullptr;
jmethodID proxyFactory = nullptr;
jmethodID dispatchMethod = nullptr;
jmethodID strictModeChanged = nullptr;
jfieldID proxyHandleField = nullptr;

void Throw(JNIEnv* env, const char* type, const char* message)
{
    if (auto cls = env->FindClass(type)) {
        env->ThrowNew(cls, message);
        env->DeleteLocalRef(cls);
    }
}

bool Transfer(int fd, void* data, size_t count, bool writing)
{
    auto* cursor = static_cast<uint8_t*>(data);
    while (count != 0) {
        const ssize_t moved = writing ? send(fd, cursor, count, MSG_NOSIGNAL)
                                      : recv(fd, cursor, count, 0);
        if (moved < 0 && errno == EINTR) {
            continue;
        }
        if (moved <= 0) {
            return false;
        }
        cursor += moved;
        count -= static_cast<size_t>(moved);
    }
    return true;
}

bool Write(int fd, const void* data, size_t count)
{
    return Transfer(fd, const_cast<void*>(data), count, true);
}

bool Read(int fd, void* data, size_t count) { return Transfer(fd, data, count, false); }

bool ConfigureSocket(int fd)
{
    const timeval timeout{10, 0};
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
}

bool GetPeer(int fd, ucred& peer)
{
    socklen_t length = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0 &&
           length == sizeof(peer) && peer.uid == getuid() && peer.pid > 0;
}

bool GetAddress(JNIEnv* env, jstring value, sockaddr_un& address)
{
    if (!value) {
        return false;
    }
    const char* path = env->GetStringUTFChars(value, nullptr);
    if (!path) {
        return false;
    }
    const size_t length = std::strlen(path);
    constexpr char suffix[] = "/a2oh-framework-probe/guest-binder.sock";
    const size_t suffixLength = sizeof(suffix) - 1;
    const bool valid = length < sizeof(address.sun_path) && length >= suffixLength &&
        std::strncmp(path, "/data/storage/", 14) == 0 &&
        std::strstr(path, "..") == nullptr &&
        std::strcmp(path + length - suffixLength, suffix) == 0;
    if (valid) {
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path, length + 1);
    }
    env->ReleaseStringUTFChars(value, path);
    return valid;
}

jint CallingUid() { return frameworkBinderThread.callingUid.value_or(static_cast<jint>(getuid())); }
jint CallingPid() { return frameworkBinderThread.callingPid.value_or(static_cast<jint>(getpid())); }
jboolean IsHandlingTransaction() { return frameworkBinderThread.active ? JNI_TRUE : JNI_FALSE; }
jint StrictPolicy() { return frameworkBinderThread.strictPolicy; }
void SetStrictPolicy(jint mask) { frameworkBinderThread.strictPolicy = mask; }
jint CallingWorkSource() { return frameworkBinderThread.workSource; }

jlong ClearIdentity()
{
    const auto token = (static_cast<uint64_t>(static_cast<uint32_t>(CallingUid())) << 32) |
                       static_cast<uint32_t>(CallingPid());
    frameworkBinderThread.callingPid.reset();
    frameworkBinderThread.callingUid.reset();
    return static_cast<jlong>(token);
}

void RestoreIdentity(JNIEnv*, jclass, jlong token)
{
    frameworkBinderThread.callingUid = static_cast<jint>(static_cast<uint64_t>(token) >> 32);
    frameworkBinderThread.callingPid = static_cast<jint>(token);
}

jlong SetWorkSource(jint uid)
{
    const auto token = (static_cast<uint64_t>(frameworkBinderThread.propagateWorkSource) << 32) |
                       static_cast<uint32_t>(CallingWorkSource());
    frameworkBinderThread.workSource = uid;
    frameworkBinderThread.propagateWorkSource = true;
    return static_cast<jlong>(token);
}

jlong ClearWorkSource() { return SetWorkSource(-1); }

void RestoreWorkSource(jlong token)
{
    frameworkBinderThread.workSource = static_cast<jint>(token);
    frameworkBinderThread.propagateWorkSource = (static_cast<uint64_t>(token) >> 32) != 0;
}

ProxyConnection* GetConnection(JNIEnv* env, jobject proxy)
{
    if (!proxy || !env->IsInstanceOf(proxy, proxyClass)) {
        return nullptr;
    }
    return reinterpret_cast<ProxyConnection*>(
        static_cast<intptr_t>(env->GetLongField(proxy, proxyHandleField)));
}

void FreeProxy(void* address) { delete static_cast<ProxyConnection*>(address); }
jlong ProxyFinalizer(JNIEnv*, jclass)
{
    return static_cast<jlong>(reinterpret_cast<intptr_t>(&FreeProxy));
}

bool SendTransaction(JNIEnv* env, ProxyConnection& proxy, jint code, FrameworkParcel& data,
                     FrameworkParcel* reply, jint flags, bool reportDisconnect = true)
{
    if (data.DataSize() != data.bytes.size() || data.bytes.size() > MaxTransactionSize) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid Binder request size");
        return false;
    }

    std::lock_guard lock(proxy.transaction);
    const Request request{RequestMagic, code, flags, static_cast<uint32_t>(data.bytes.size())};
    const int fd = proxy.socket.Fd();
    if (fd < 0 || !Write(fd, &request, sizeof(request)) ||
        !Write(fd, data.bytes.data(), data.bytes.size())) {
        proxy.socket.Reset();
        if (reportDisconnect) {
            Throw(env, "android/os/DeadObjectException", "Guest Binder endpoint disconnected");
        }
        return false;
    }
    if ((flags & OneWay) != 0) {
        return true;
    }

    Reply header{};
    if (!Read(fd, &header, sizeof(header)) || header.length > MaxTransactionSize ||
        header.status > ReplyStatus::DispatchFailure) {
        proxy.socket.Reset();
        if (reportDisconnect) {
            Throw(env, "android/os/DeadObjectException", "Guest Binder reply unavailable");
        }
        return false;
    }

    FrameworkParcel incoming;
    try {
        incoming.bytes.resize(header.length);
    } catch (const std::bad_alloc&) {
        proxy.socket.Reset();
        Throw(env, "java/lang/OutOfMemoryError", "Could not allocate Binder reply");
        return false;
    }
    if (!Read(fd, incoming.bytes.data(), incoming.bytes.size())) {
        proxy.socket.Reset();
        if (reportDisconnect) {
            Throw(env, "android/os/DeadObjectException", "Incomplete guest Binder reply");
        }
        return false;
    }
    if (header.status == ReplyStatus::DispatchFailure) {
        Throw(env, "android/os/RemoteException", "Guest Binder could not dispatch the transaction");
        return false;
    }
    if (reply) {
        *reply = std::move(incoming);
    }
    return header.status == ReplyStatus::Handled;
}

jboolean Transact(JNIEnv* env, jobject proxy, jint code, jobject request, jobject reply, jint flags)
{
    auto* connection = GetConnection(env, proxy);
    auto* data = GetFrameworkParcel(env, request);
    auto* response = GetFrameworkParcel(env, reply);
    if (!connection || !data) {
        Throw(env, "java/lang/IllegalArgumentException", "Binder transaction requires a request Parcel");
        return JNI_FALSE;
    }
    return SendTransaction(env, *connection, code, *data, response, flags) ? JNI_TRUE : JNI_FALSE;
}

jstring GetDescriptor(JNIEnv* env, jobject proxy)
{
    auto* connection = GetConnection(env, proxy);
    FrameworkParcel data;
    FrameworkParcel reply;
    if (!connection || !SendTransaction(env, *connection, InterfaceTransaction, data, &reply, 0)) {
        return nullptr;
    }
    return ReadFrameworkParcelString16(env, reply);
}

jboolean Ping(JNIEnv* env, jobject proxy)
{
    auto* connection = GetConnection(env, proxy);
    FrameworkParcel data;
    return connection && SendTransaction(env, *connection, PingTransaction, data, nullptr, 0, false)
        ? JNI_TRUE : JNI_FALSE;
}

jboolean IsAlive(JNIEnv* env, jobject proxy)
{
    auto* connection = GetConnection(env, proxy);
    if (!connection) {
        return JNI_FALSE;
    }
    std::lock_guard lock(connection->transaction);
    pollfd endpoint{connection->socket.Fd(), POLLRDHUP, 0};
    return endpoint.fd >= 0 && poll(&endpoint, 1, 0) >= 0 &&
           !(endpoint.revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL)) ? JNI_TRUE : JNI_FALSE;
}

bool ServeRequests(JNIEnv* env, jobject binder, int fd, const ucred& peer)
{
    for (;;) {
        Request request{};
        if (!Read(fd, &request, sizeof(request))) {
            return true;
        }
        if (request.magic != RequestMagic || request.length > MaxTransactionSize) {
            return false;
        }

        FrameworkParcel data;
        FrameworkParcel reply;
        data.bytes.resize(request.length);
        if (!Read(fd, data.bytes.data(), data.bytes.size())) {
            return false;
        }

        const bool oneway = (request.flags & OneWay) != 0;
        jboolean handled = JNI_TRUE;
        const auto original = frameworkBinderThread;
        frameworkBinderThread = {};
        frameworkBinderThread.active = true;
        frameworkBinderThread.flags = request.flags;
        frameworkBinderThread.callingPid = oneway ? 0 : peer.pid;
        frameworkBinderThread.callingUid = peer.uid;
        if (request.code != PingTransaction) {
            handled = env->CallBooleanMethod(binder, dispatchMethod, request.code,
                static_cast<jlong>(reinterpret_cast<intptr_t>(&data)),
                static_cast<jlong>(reinterpret_cast<intptr_t>(&reply)), request.flags);
        }
        bool failed = env->ExceptionCheck();
        if (failed) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        ApplyFrameworkStrictPolicy(env, original.strictPolicy);
        frameworkBinderThread = original;
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            failed = true;
        }
        if (!oneway) {
            failed |= reply.bytes.size() > MaxTransactionSize;
            const auto status = failed ? ReplyStatus::DispatchFailure
                                       : (handled == JNI_TRUE ? ReplyStatus::Handled : ReplyStatus::Unhandled);
            const uint32_t length = status == ReplyStatus::Handled ? reply.bytes.size() : 0;
            const Reply header{status, length};
            if (!Write(fd, &header, sizeof(header)) || !Write(fd, reply.bytes.data(), length)) {
                return false;
            }
        }
    }
}

jboolean Serve(JNIEnv* env, jclass, jstring socketPath, jobject binder)
{
    sockaddr_un address{};
    if (!binder || !GetAddress(env, socketPath, address)) {
        return JNI_FALSE;
    }
    // Both processes already share the app's private files directory.
    struct stat previous{};
    if (lstat(address.sun_path, &previous) == 0) {
        if (!S_ISSOCK(previous.st_mode) || previous.st_uid != getuid() || unlink(address.sun_path) != 0) {
            return JNI_FALSE;
        }
    }

    Socket listener(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (listener.Fd() < 0 || bind(listener.Fd(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        return JNI_FALSE;
    }
    if (chmod(address.sun_path, S_IRUSR | S_IWUSR) != 0 || listen(listener.Fd(), 1) != 0) {
        unlink(address.sun_path);
        return JNI_FALSE;
    }
    pollfd ready{listener.Fd(), POLLIN, 0};
    Socket peer(poll(&ready, 1, 10000) > 0 ? accept4(listener.Fd(), nullptr, nullptr, SOCK_CLOEXEC) : -1);
    unlink(address.sun_path);
    ucred identity{};
    if (peer.Fd() < 0 || !GetPeer(peer.Fd(), identity) || !ConfigureSocket(peer.Fd())) {
        return JNI_FALSE;
    }
    try {
        return ServeRequests(env, binder, peer.Fd(), identity) ? JNI_TRUE : JNI_FALSE;
    } catch (const std::bad_alloc&) {
        Throw(env, "java/lang/OutOfMemoryError", "Could not allocate Binder request");
        return JNI_FALSE;
    }
}

jobject Connect(JNIEnv* env, jclass, jstring socketPath)
{
    sockaddr_un address{};
    if (!GetAddress(env, socketPath, address)) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid guest Binder endpoint");
        return nullptr;
    }
    auto connection = std::unique_ptr<ProxyConnection>(new (std::nothrow) ProxyConnection);
    if (!connection) {
        Throw(env, "java/lang/OutOfMemoryError", "Could not allocate Binder proxy");
        return nullptr;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    do {
        connection->socket.Reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        const int fd = connection->socket.Fd();
        if (fd < 0) {
            break;
        }
        if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
            ucred identity{};
            if (!GetPeer(fd, identity) || identity.pid == getpid() || !ConfigureSocket(fd)) {
                break;
            }
            const auto key = reinterpret_cast<intptr_t>(connection.release());
            return env->CallStaticObjectMethod(proxyClass, proxyFactory,
                                               static_cast<jlong>(key), static_cast<jlong>(key));
        }
        if (errno != ENOENT && errno != ECONNREFUSED && errno != EINTR) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    } while (std::chrono::steady_clock::now() < deadline);
    Throw(env, "android/os/RemoteException", "Could not connect to guest Binder endpoint");
    return nullptr;
}

void Close(JNIEnv* env, jclass, jobject proxy)
{
    if (auto* connection = GetConnection(env, proxy)) {
        std::lock_guard lock(connection->transaction);
        connection->socket.Reset();
    }
}

}  // namespace

void ApplyFrameworkStrictPolicy(JNIEnv* env, jint policy)
{
    if (policy != frameworkBinderThread.strictPolicy) {
        frameworkBinderThread.strictPolicy = policy;
        env->CallStaticVoidMethod(strictModeClass, strictModeChanged, policy);
    }
}

bool RegisterFrameworkBinderTransactions(JNIEnv* env, jclass binder)
{
    const JNINativeMethod binderMethods[] = {
        {"getCallingPid", "()I", reinterpret_cast<void*>(CallingPid)},
        {"getCallingUid", "()I", reinterpret_cast<void*>(CallingUid)},
        {"isHandlingTransaction", "()Z", reinterpret_cast<void*>(IsHandlingTransaction)},
        {"getThreadStrictModePolicy", "()I", reinterpret_cast<void*>(StrictPolicy)},
        {"setThreadStrictModePolicy", "(I)V", reinterpret_cast<void*>(SetStrictPolicy)},
        {"clearCallingIdentity", "()J", reinterpret_cast<void*>(ClearIdentity)},
        {"restoreCallingIdentity", "(J)V", reinterpret_cast<void*>(RestoreIdentity)},
        {"getCallingWorkSourceUid", "()I", reinterpret_cast<void*>(CallingWorkSource)},
        {"setCallingWorkSourceUid", "(I)J", reinterpret_cast<void*>(SetWorkSource)},
        {"clearCallingWorkSource", "()J", reinterpret_cast<void*>(ClearWorkSource)},
        {"restoreCallingWorkSource", "(J)V", reinterpret_cast<void*>(RestoreWorkSource)},
    };
    if (env->RegisterNatives(binder, binderMethods, sizeof(binderMethods) / sizeof(binderMethods[0])) != JNI_OK) {
        return false;
    }
    dispatchMethod = env->GetMethodID(binder, "execTransact", "(IJJI)Z");
    if (!dispatchMethod) {
        return false;
    }

    jclass strictMode = env->FindClass("android/os/StrictMode");
    if (!strictMode) {
        return false;
    }
    strictModeClass = reinterpret_cast<jclass>(env->NewGlobalRef(strictMode));
    env->DeleteLocalRef(strictMode);
    if (!strictModeClass) {
        return false;
    }
    strictModeChanged = env->GetStaticMethodID(strictModeClass, "onBinderStrictModePolicyChange", "(I)V");
    if (!strictModeChanged) {
        return false;
    }

    const JNINativeMethod proxyMethods[] = {
        {"getNativeFinalizer", "()J", reinterpret_cast<void*>(ProxyFinalizer)},
        {"transactNative", "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z", reinterpret_cast<void*>(Transact)},
        {"getInterfaceDescriptor", "()Ljava/lang/String;", reinterpret_cast<void*>(GetDescriptor)},
        {"pingBinder", "()Z", reinterpret_cast<void*>(Ping)},
        {"isBinderAlive", "()Z", reinterpret_cast<void*>(IsAlive)},
    };
    jclass proxy = env->FindClass("android/os/BinderProxy");
    if (!proxy || env->RegisterNatives(proxy, proxyMethods, sizeof(proxyMethods) / sizeof(proxyMethods[0])) != JNI_OK) {
        return false;
    }
    proxyClass = reinterpret_cast<jclass>(env->NewGlobalRef(proxy));
    env->DeleteLocalRef(proxy);
    if (!proxyClass) {
        return false;
    }
    proxyFactory = env->GetStaticMethodID(proxyClass, "getInstance", "(JJ)Landroid/os/BinderProxy;");
    proxyHandleField = proxyFactory ? env->GetFieldID(proxyClass, "mNativeData", "J") : nullptr;
    if (!proxyHandleField) {
        return false;
    }

    const JNINativeMethod bridgeMethods[] = {
        {"connect", "(Ljava/lang/String;)Landroid/os/IBinder;", reinterpret_cast<void*>(Connect)},
        {"serve", "(Ljava/lang/String;Landroid/os/Binder;)Z", reinterpret_cast<void*>(Serve)},
        {"close", "(Landroid/os/IBinder;)V", reinterpret_cast<void*>(Close)},
    };
    jclass bridge = env->FindClass("org/example/frameworkprobe/BinderTransactionAudit");
    if (!bridge) {
        return false;
    }
    const jint result = env->RegisterNatives(bridge, bridgeMethods, sizeof(bridgeMethods) / sizeof(bridgeMethods[0]));
    env->DeleteLocalRef(bridge);
    return result == JNI_OK && !env->ExceptionCheck();
}

