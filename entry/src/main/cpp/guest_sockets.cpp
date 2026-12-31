#include <fcntl.h>
#include <netdb.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jni.h"

namespace {
jfieldID descriptor;
void Errno(JNIEnv* env, const char* operation, int error = errno) {
    jclass type = env->FindClass("android/system/ErrnoException");
    if (!type)
        return;
    jmethodID constructor = env->GetMethodID(type, "<init>", "(Ljava/lang/String;I)V");
    jstring name = env->NewStringUTF(operation);
    auto exception = static_cast<jthrowable>(env->NewObject(type, constructor, name, error));
    if (exception)
        env->Throw(exception);
}
int Fd(JNIEnv* env, jobject file) {
    return file ? env->GetIntField(file, descriptor) : -1;
}
jobject File(JNIEnv* env, int fd) {
    jclass type = env->FindClass("java/io/FileDescriptor");
    jobject file = env->NewObject(type, env->GetMethodID(type, "<init>", "()V"));
    if (file)
        env->SetIntField(file, descriptor, fd);
    else
        close(fd);
    return file;
}
jobject Socket(JNIEnv* env, jobject, jint domain, jint kind, jint protocol) {
    int fd = socket(domain, kind | SOCK_CLOEXEC, protocol);
    if (fd < 0) {
        const int error = errno;
        std::printf("CLOUD: GUEST_SOCKET_FAILED domain=%d type=%d protocol=%d errno=%d\n", domain, kind, protocol, error);
        Errno(env, "socket", error);
        return nullptr;
    }
    return File(env, fd);
}
int SocketFamily(int fd) {
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    return getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0 ? address.ss_family
                                                                                : AF_UNSPEC;
}
struct Endpoint {
    sockaddr_storage storage{};
    socklen_t length = 0;
};
bool Address(JNIEnv* env, int fd, jobject address, jint port, Endpoint& output) {
    if (!address || port < 0 || port > 65535) {
        Errno(env, "socket address", EINVAL);
        return false;
    }
    jclass type = env->GetObjectClass(address);
    auto bytes =
        static_cast<jbyteArray>(env->CallObjectMethod(address, env->GetMethodID(type, "getAddress", "()[B")));
    if (env->ExceptionCheck() || !bytes)
        return false;
    const jsize size = env->GetArrayLength(bytes);
    unsigned char raw[16]{};
    if (size != 4 && size != 16) {
        Errno(env, "socket address", EAFNOSUPPORT);
        return false;
    }
    env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(raw));
    if (env->ExceptionCheck())
        return false;
    if (size == 16 || SocketFamily(fd) == AF_INET6) {
        auto& v6 = reinterpret_cast<sockaddr_in6&>(output.storage);
        v6.sin6_family = AF_INET6;
        v6.sin6_port = htons(port);
        if (size == 4) {
            if (raw[0] || raw[1] || raw[2] || raw[3]) {
                v6.sin6_addr.s6_addr[10] = 0xff;
                v6.sin6_addr.s6_addr[11] = 0xff;
            }
            std::memcpy(v6.sin6_addr.s6_addr + 12, raw, 4);
        } else {
            std::memcpy(v6.sin6_addr.s6_addr, raw, 16);
            jmethodID scope = env->GetMethodID(type, "getScopeId", "()I");
            if (scope)
                v6.sin6_scope_id = env->CallIntMethod(address, scope);
            if (env->ExceptionCheck())
                return false;
        }
        output.length = sizeof(v6);
    } else {
        auto& v4 = reinterpret_cast<sockaddr_in&>(output.storage);
        v4.sin_family = AF_INET;
        v4.sin_port = htons(port);
        std::memcpy(&v4.sin_addr, raw, 4);
        output.length = sizeof(v4);
    }
    return true;
}
bool SocketAddress(JNIEnv* env, int fd, jobject address, Endpoint& endpoint) {
    jclass type = env->FindClass("java/net/InetSocketAddress");
    if (!address || !env->IsInstanceOf(address, type)) {
        Errno(env, "socket address", EAFNOSUPPORT);
        return false;
    }
    jobject ip =
        env->CallObjectMethod(address, env->GetMethodID(type, "getAddress", "()Ljava/net/InetAddress;"));
    jint port = env->CallIntMethod(address, env->GetMethodID(type, "getPort", "()I"));
    return !env->ExceptionCheck() && Address(env, fd, ip, port, endpoint);
}
void ConnectAddress(JNIEnv* env, jobject, jobject file, jobject ip, jint port) {
    Endpoint address;
    int fd = Fd(env, file);
    if (Address(env, fd, ip, port, address) &&
        connect(fd, reinterpret_cast<sockaddr*>(&address.storage), address.length) != 0)
        Errno(env, "connect");
}
void ConnectSocket(JNIEnv* env, jobject, jobject file, jobject ip) {
    Endpoint address;
    int fd = Fd(env, file);
    if (SocketAddress(env, fd, ip, address) &&
        connect(fd, reinterpret_cast<sockaddr*>(&address.storage), address.length) != 0)
        Errno(env, "connect");
}
void BindAddress(JNIEnv* env, jobject, jobject file, jobject ip, jint port) {
    Endpoint address;
    int fd = Fd(env, file);
    if (Address(env, fd, ip, port, address) &&
        bind(fd, reinterpret_cast<sockaddr*>(&address.storage), address.length) != 0)
        Errno(env, "bind");
}
void Listen(JNIEnv* env, jobject, jobject file, jint backlog) {
    if (listen(Fd(env, file), backlog) != 0) Errno(env, "listen");
}
void BindSocket(JNIEnv* env, jobject, jobject file, jobject ip) {
    Endpoint address;
    int fd = Fd(env, file);
    if (SocketAddress(env, fd, ip, address) &&
        bind(fd, reinterpret_cast<sockaddr*>(&address.storage), address.length) != 0)
        Errno(env, "bind");
}
jobject MakeAddress(JNIEnv* env, const sockaddr_storage& storage) {
    const bool six = storage.ss_family == AF_INET6;
    if (!six && storage.ss_family != AF_INET) {
        Errno(env, "socket address", EAFNOSUPPORT);
        return nullptr;
    }
    const auto& v6 = reinterpret_cast<const sockaddr_in6&>(storage);
    const auto& v4 = reinterpret_cast<const sockaddr_in&>(storage);
    int port = ntohs(six ? v6.sin6_port : v4.sin_port);
    const bool mapped = six && IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr);
    int size = six && !mapped ? 16 : 4;
    const void* raw = mapped ? static_cast<const void*>(v6.sin6_addr.s6_addr + 12)
                      : six  ? static_cast<const void*>(&v6.sin6_addr)
                             : static_cast<const void*>(&v4.sin_addr);
    auto bytes = env->NewByteArray(size);
    env->SetByteArrayRegion(bytes, 0, size, static_cast<const jbyte*>(raw));
    jclass inet = env->FindClass("java/net/InetAddress");
    jobject ip = env->CallStaticObjectMethod(
        inet, env->GetStaticMethodID(inet, "getByAddress", "([B)Ljava/net/InetAddress;"), bytes);
    if (env->ExceptionCheck())
        return nullptr;
    jclass type = env->FindClass("java/net/InetSocketAddress");
    return env->NewObject(type, env->GetMethodID(type, "<init>", "(Ljava/net/InetAddress;I)V"), ip, port);
}
jobject Accept(JNIEnv* env, jobject, jobject file, jobject peer) {
    jfieldID holder = nullptr;
    if (peer) {
        jclass type = env->FindClass("java/net/InetSocketAddress");
        if (!type) return nullptr;
        if (!env->IsInstanceOf(peer, type)) {
            Errno(env, "accept", EAFNOSUPPORT);
            return nullptr;
        }
        holder = env->GetFieldID(type, "holder", "Ljava/net/InetSocketAddress$InetSocketAddressHolder;");
        if (!holder) return nullptr;
    }
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    int fd = accept4(Fd(env, file), reinterpret_cast<sockaddr*>(&address), &length, SOCK_CLOEXEC);
    if (fd < 0) {
        Errno(env, "accept");
        return nullptr;
    }
    if (peer) {
        jobject endpoint = MakeAddress(env, address);
        if (!endpoint || env->ExceptionCheck()) {
            close(fd);
            return nullptr;
        }
        jobject value = env->GetObjectField(endpoint, holder);
        env->SetObjectField(peer, holder, value);
        if (env->ExceptionCheck()) {
            close(fd);
            return nullptr;
        }
    }
    return File(env, fd);
}
template <bool Peer>
jobject Name(JNIEnv* env, jobject, jobject file) {
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    const int fd = Fd(env, file);
    const int rc = Peer ? getpeername(fd, reinterpret_cast<sockaddr*>(&address), &length)
                        : getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
    if (rc != 0) {
        Errno(env, Peer ? "getpeername" : "getsockname");
        return nullptr;
    }
    return MakeAddress(env, address);
}
jint FcntlVoid(JNIEnv* env, jobject, jobject file, jint command) {
    int rc = fcntl(Fd(env, file), command);
    if (rc == -1)
        Errno(env, "fcntl");
    return rc;
}
jint FcntlInt(JNIEnv* env, jobject, jobject file, jint command, jint value) {
    int rc = fcntl(Fd(env, file), command, value);
    if (rc == -1)
        Errno(env, "fcntl");
    return rc;
}
void SetInt(JNIEnv* env, jobject, jobject file, jint level, jint option, jint value) {
    if (setsockopt(Fd(env, file), level, option, &value, sizeof(value)) != 0)
        Errno(env, "setsockopt");
}
jint GetInt(JNIEnv* env, jobject, jobject file, jint level, jint option) {
    int value = 0;
    socklen_t length = sizeof(value);
    if (getsockopt(Fd(env, file), level, option, &value, &length) != 0)
        Errno(env, "getsockopt");
    return value;
}
void SetTimeval(JNIEnv* env, jobject, jobject file, jint level, jint option, jobject input) {
    jclass type = env->GetObjectClass(input);
    timeval value{env->GetLongField(input, env->GetFieldID(type, "tv_sec", "J")),
                  env->GetLongField(input, env->GetFieldID(type, "tv_usec", "J"))};
    if (!env->ExceptionCheck() && setsockopt(Fd(env, file), level, option, &value, sizeof(value)) != 0)
        Errno(env, "setsockopt");
}
jobject GetTimeval(JNIEnv* env, jobject, jobject file, jint level, jint option) {
    timeval value{};
    socklen_t length = sizeof(value);
    if (getsockopt(Fd(env, file), level, option, &value, &length) != 0) {
        Errno(env, "getsockopt");
        return nullptr;
    }
    jclass type = env->FindClass("android/system/StructTimeval");
    return env->NewObject(type, env->GetMethodID(type, "<init>", "(JJ)V"), jlong(value.tv_sec),
                          jlong(value.tv_usec));
}
void Shutdown(JNIEnv* env, jobject, jobject file, jint how) {
    if (shutdown(Fd(env, file), how) != 0)
        Errno(env, "shutdown");
}
jint Poll(JNIEnv* env, jobject, jobjectArray entries, jint timeout) {
    const jsize count = env->GetArrayLength(entries);
    std::vector<pollfd> fds(count);
    jclass type = env->FindClass("android/system/StructPollfd");
    jfieldID fd = env->GetFieldID(type, "fd", "Ljava/io/FileDescriptor;");
    jfieldID events = env->GetFieldID(type, "events", "S");
    jfieldID revents = env->GetFieldID(type, "revents", "S");
    for (jsize i = 0; i < count; ++i) {
        jobject entry = env->GetObjectArrayElement(entries, i);
        if (!entry) {
            fds[i].fd = -1;
            continue;
        }
        jobject file = env->GetObjectField(entry, fd);
        fds[i].fd = Fd(env, file);
        fds[i].events = env->GetShortField(entry, events);
        env->DeleteLocalRef(file);
        env->DeleteLocalRef(entry);
    }
    if (env->ExceptionCheck())
        return -1;
    int rc = poll(fds.data(), fds.size(), timeout);
    if (rc < 0) {
        Errno(env, "poll");
        return -1;
    }
    for (jsize i = 0; i < count; ++i) {
        jobject entry = env->GetObjectArrayElement(entries, i);
        if (entry) {
            env->SetShortField(entry, revents, fds[i].revents);
            env->DeleteLocalRef(entry);
        }
    }
    return rc;
}
ssize_t Data(JNIEnv* env, jobject data, jint offset, jint size, int fd, jint flags, bool receive,
             const Endpoint* endpoint, jobject sender = nullptr) {
    if (!data || offset < 0 || size < 0) {
        Errno(env, "socket buffer", EINVAL);
        return -1;
    }
    jbyteArray array = nullptr;
    std::vector<jbyte> copy;
    void* dataPtr;
    if (env->IsInstanceOf(data, env->FindClass("[B"))) {
        array = static_cast<jbyteArray>(data);
        if (offset > env->GetArrayLength(array) - size) {
            Errno(env, "socket buffer", EINVAL);
            return -1;
        }
        copy.resize(size);
        dataPtr = copy.data();
        if (!receive && size) env->GetByteArrayRegion(array, offset, size, copy.data());
        if (env->ExceptionCheck()) return -1;
    } else {
        auto* bytes = static_cast<jbyte*>(env->GetDirectBufferAddress(data));
        if (!bytes || offset > env->GetDirectBufferCapacity(data) - size) {
            Errno(env, "socket buffer", EINVAL);
            return -1;
        }
        dataPtr = bytes + offset;
    }
    sockaddr_storage source{};
    socklen_t length = sizeof(source);
    auto* address = sender ? reinterpret_cast<sockaddr*>(&source) : nullptr;
    ssize_t result = receive
        ? recvfrom(fd, dataPtr, size, flags, address, sender ? &length : nullptr)
        : sendto(fd, dataPtr, size, flags | MSG_NOSIGNAL,
                 endpoint ? reinterpret_cast<const sockaddr*>(&endpoint->storage) : nullptr,
                 endpoint ? endpoint->length : 0);
    if (result < 0) {
        Errno(env, receive ? "recvfrom" : "sendto");
        return -1;
    }
    // MSG_TRUNC may report a larger wire length than the destination buffer.
    if (receive && array && result > 0)
        env->SetByteArrayRegion(array, offset, std::min<ssize_t>(result, size), copy.data());
    if (sender && length && !env->ExceptionCheck()) {
        jobject peer = MakeAddress(env, source);
        if (!peer || env->ExceptionCheck()) return -1;
        jfieldID holder = env->GetFieldID(env->GetObjectClass(peer), "holder",
                                         "Ljava/net/InetSocketAddress$InetSocketAddressHolder;");
        if (!holder) return -1;
        env->SetObjectField(sender, holder, env->GetObjectField(peer, holder));
        static std::once_flag notified;
        if (!env->ExceptionCheck()) std::call_once(notified, [] { std::puts("CLOUD: GUEST_DATAGRAM_RECEIVED"); });
    }
    return result;
}
jint Receive(JNIEnv* env, jobject, jobject file, jobject data, jint offset, jint size, jint flags,
             jobject sender) {
    return Data(env, data, offset, size, Fd(env, file), flags, true, nullptr, sender);
}
jint SendIp(JNIEnv* env, jobject, jobject file, jobject data, jint offset, jint size, jint flags, jobject ip,
            jint port) {
    Endpoint endpoint;
    int fd = Fd(env, file);
    if (ip && !Address(env, fd, ip, port, endpoint))
        return -1;
    return Data(env, data, offset, size, fd, flags, false, ip ? &endpoint : nullptr);
}
jint SendSocket(JNIEnv* env, jobject, jobject file, jobject data, jint offset, jint size, jint flags,
                jobject address) {
    Endpoint endpoint;
    int fd = Fd(env, file);
    if (address && !SocketAddress(env, fd, address, endpoint))
        return -1;
    return Data(env, data, offset, size, fd, flags, false, address ? &endpoint : nullptr);
}

void SocketPair(JNIEnv* env, jobject, jint family, jint type, jint protocol, jobject first, jobject second) {
    if (!first || !second || env->IsSameObject(first, second)) {
        Errno(env, "socketpair", EINVAL);
        return;
    }
    int pair[2];
    if (socketpair(family, type | SOCK_CLOEXEC, protocol, pair) < 0) {
        Errno(env, "socketpair");
        return;
    }
    env->SetIntField(first, descriptor, pair[0]);
    env->SetIntField(second, descriptor, pair[1]);
}

jobject GetLinger(JNIEnv* env, jobject, jobject file, jint level, jint option) {
    linger value{};
    socklen_t length = sizeof(value);
    if (getsockopt(Fd(env, file), level, option, &value, &length) != 0) {
        Errno(env, "getsockopt");
        return nullptr;
    }
    jclass type = env->FindClass("android/system/StructLinger");
    return env->NewObject(type, env->GetMethodID(type, "<init>", "(II)V"), value.l_onoff, value.l_linger);
}
void SetLinger(JNIEnv* env, jobject, jobject file, jint level, jint option, jobject input) {
    jclass type = env->GetObjectClass(input);
    linger value{env->GetIntField(input, env->GetFieldID(type, "l_onoff", "I")),
                 env->GetIntField(input, env->GetFieldID(type, "l_linger", "I"))};
    if (!env->ExceptionCheck() && setsockopt(Fd(env, file), level, option, &value, sizeof(value)) != 0)
        Errno(env, "setsockopt");
}
jstring GetNameInfo(JNIEnv* env, jobject, jobject ip, jint flags) {
    Endpoint endpoint;
    if (!Address(env, -1, ip, 0, endpoint)) return nullptr;
    char host[NI_MAXHOST]{};
    int result = getnameinfo(reinterpret_cast<const sockaddr*>(&endpoint.storage), endpoint.length,
                             host, sizeof(host), nullptr, 0, flags);
    if (result == 0) return env->NewStringUTF(host);
    jclass type = env->FindClass("android/system/GaiException");
    jmethodID init = env->GetMethodID(type, "<init>", "(Ljava/lang/String;I)V");
    auto error = static_cast<jthrowable>(env->NewObject(type, init, env->NewStringUTF("getnameinfo"), result));
    if (error) env->Throw(error);
    return nullptr;
}

void StreamError(JNIEnv* env, int error) {
    if (env->ExceptionCheck()) return;
    const char* type = error == ETIMEDOUT || error == EAGAIN ? "java/net/SocketTimeoutException" :
                       error == ECONNRESET || error == EPIPE ? "sun/net/ConnectionResetException" :
                       "java/net/SocketException";
    env->ThrowNew(env->FindClass(type), strerror(error));
}
bool CheckStreamRange(JNIEnv* env, jbyteArray bytes, jint offset, jint count) {
    if (!bytes || offset < 0 || count < 0 || offset > env->GetArrayLength(bytes) - count) {
        env->ThrowNew(env->FindClass("java/lang/IndexOutOfBoundsException"), "Invalid socket stream range");
        return false;
    }
    return true;
}
void StreamWrite(JNIEnv* env, jobject, jobject file, jbyteArray bytes, jint offset, jint count) {
    if (!CheckStreamRange(env, bytes, offset, count)) return;
    const int fd = Fd(env, file);
    jbyte chunk[16384];
    while (count > 0) {
        const jint size = std::min<jint>(count, sizeof(chunk));
        env->GetByteArrayRegion(bytes, offset, size, chunk);
        if (env->ExceptionCheck()) return;
        ssize_t sent;
        do { sent = send(fd, chunk, size, MSG_NOSIGNAL); } while (sent < 0 && errno == EINTR);
        if (sent <= 0) { StreamError(env, sent == 0 ? EPIPE : errno); return; }
        offset += sent;
        count -= sent;
    }
}
jint StreamRead(JNIEnv* env, jobject, jobject file, jbyteArray bytes, jint offset, jint count, jint timeout) {
    if (!CheckStreamRange(env, bytes, offset, count) || count == 0) return 0;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout);
    const int fd = Fd(env, file);
    jbyte chunk[16384];
    while (true) {
        if (timeout > 0) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (remaining < 0) { StreamError(env, ETIMEDOUT); return -1; }
            pollfd pending{fd, POLLIN, 0};
            int ready = poll(&pending, 1, std::max<int64_t>(1, remaining));
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) { StreamError(env, ready == 0 ? ETIMEDOUT : errno); return -1; }
        }
        ssize_t received = recv(fd, chunk, std::min<jint>(count, sizeof(chunk)), timeout > 0 ? MSG_DONTWAIT : 0);
        if (received < 0 && (errno == EINTR || (timeout > 0 && errno == EAGAIN))) continue;
        if (received < 0) { StreamError(env, errno); return -1; }
        if (received > 0) env->SetByteArrayRegion(bytes, offset, received, chunk);
        return static_cast<jint>(received);
    }
}

// The A2OH core stub initializes file constants but leaves network fields at zero.
// Populate the Linux ABI values before the APK initializes its networking classes.
bool InitializeNetworkConstants(JNIEnv* env) {
    jclass type = env->FindClass("android/system/OsConstants");
    if (!type) return false;
    jfieldID family = env->GetStaticFieldID(type, "AF_INET6", "I");
    jfieldID stream = env->GetStaticFieldID(type, "SOCK_STREAM", "I");
    if (!family || !stream) return false;
    std::printf("CLOUD: GUEST_NETWORK_CONSTANTS_BEFORE AF_INET6=%d SOCK_STREAM=%d\n",
        env->GetStaticIntField(type, family), env->GetStaticIntField(type, stream));
#define NET_CONSTANT(name) {#name, name}
    const struct { const char* name; jint value; } values[] = {
        NET_CONSTANT(AF_UNSPEC), NET_CONSTANT(AF_UNIX), NET_CONSTANT(AF_INET), NET_CONSTANT(AF_INET6),
        NET_CONSTANT(SOCK_STREAM), NET_CONSTANT(SOCK_DGRAM), NET_CONSTANT(SOCK_RAW), NET_CONSTANT(SOCK_SEQPACKET),
        NET_CONSTANT(SOCK_NONBLOCK), NET_CONSTANT(SOCK_CLOEXEC), NET_CONSTANT(SOL_SOCKET),
        NET_CONSTANT(IP_MULTICAST_ALL), NET_CONSTANT(IPPROTO_IP), NET_CONSTANT(IPPROTO_IPV6), NET_CONSTANT(IPPROTO_TCP), NET_CONSTANT(IPPROTO_UDP),
        // BlockGuardOs.accept checks the new socket family before tagging the descriptor.
        NET_CONSTANT(SO_DOMAIN), NET_CONSTANT(SO_ERROR), NET_CONSTANT(SO_TYPE), NET_CONSTANT(SO_BROADCAST), NET_CONSTANT(SO_KEEPALIVE),
        NET_CONSTANT(SO_REUSEADDR), NET_CONSTANT(SO_REUSEPORT), NET_CONSTANT(SO_RCVBUF), NET_CONSTANT(SO_SNDBUF),
        NET_CONSTANT(SO_RCVTIMEO), NET_CONSTANT(SO_SNDTIMEO), NET_CONSTANT(SO_LINGER), NET_CONSTANT(SO_OOBINLINE),
        NET_CONSTANT(TCP_NODELAY), NET_CONSTANT(IPV6_V6ONLY), NET_CONSTANT(IPV6_TCLASS), NET_CONSTANT(IP_TOS), NET_CONSTANT(IP_TTL),
        NET_CONSTANT(SHUT_RD), NET_CONSTANT(SHUT_WR), NET_CONSTANT(SHUT_RDWR), NET_CONSTANT(FIONREAD),
        NET_CONSTANT(POLLIN), NET_CONSTANT(POLLOUT), NET_CONSTANT(POLLERR), NET_CONSTANT(POLLHUP), NET_CONSTANT(POLLNVAL),
        NET_CONSTANT(POLLPRI), NET_CONSTANT(MSG_PEEK), NET_CONSTANT(MSG_DONTWAIT), NET_CONSTANT(MSG_NOSIGNAL),
        NET_CONSTANT(MSG_WAITALL), NET_CONSTANT(MSG_OOB), NET_CONSTANT(EINPROGRESS), NET_CONSTANT(EALREADY),
        NET_CONSTANT(EAFNOSUPPORT), NET_CONSTANT(ENETUNREACH), NET_CONSTANT(EHOSTUNREACH), NET_CONSTANT(EISCONN),
        NET_CONSTANT(ENOTCONN), NET_CONSTANT(ECONNABORTED), NET_CONSTANT(ENOPROTOOPT), NET_CONSTANT(EADDRINUSE),
        NET_CONSTANT(EADDRNOTAVAIL), NET_CONSTANT(EOPNOTSUPP), NET_CONSTANT(ENOSYS), NET_CONSTANT(EDESTADDRREQ),
        NET_CONSTANT(ETIMEDOUT), NET_CONSTANT(ECONNREFUSED), NET_CONSTANT(ECONNRESET), NET_CONSTANT(EAGAIN),
        NET_CONSTANT(EWOULDBLOCK), NET_CONSTANT(EPIPE), NET_CONSTANT(EINTR), NET_CONSTANT(ENOTSOCK),
        NET_CONSTANT(AI_PASSIVE), NET_CONSTANT(AI_CANONNAME), NET_CONSTANT(AI_NUMERICHOST), NET_CONSTANT(AI_V4MAPPED),
        NET_CONSTANT(AI_ALL), NET_CONSTANT(AI_ADDRCONFIG), NET_CONSTANT(AI_NUMERICSERV),
        NET_CONSTANT(NI_NUMERICHOST), NET_CONSTANT(NI_NUMERICSERV), NET_CONSTANT(NI_NAMEREQD),
        NET_CONSTANT(NI_DGRAM), NET_CONSTANT(NI_NOFQDN),
        NET_CONSTANT(EAI_AGAIN), NET_CONSTANT(EAI_BADFLAGS), NET_CONSTANT(EAI_FAIL), NET_CONSTANT(EAI_FAMILY),
        NET_CONSTANT(EAI_MEMORY), NET_CONSTANT(EAI_NONAME), NET_CONSTANT(EAI_SERVICE), NET_CONSTANT(EAI_SOCKTYPE),
        NET_CONSTANT(EAI_SYSTEM), NET_CONSTANT(EAI_OVERFLOW),
    };
#undef NET_CONSTANT
    for (const auto& entry : values) {
        jfieldID field = env->GetStaticFieldID(type, entry.name, "I");
        if (field) env->SetStaticIntField(type, field, entry.value);
        else if (env->ExceptionCheck()) env->ExceptionClear(); // Some Linux options are not exposed by API 30.
    }
    std::printf("CLOUD: GUEST_NETWORK_CONSTANTS_READY AF_INET6=%d SOCK_STREAM=%d\n",
        env->GetStaticIntField(type, family), env->GetStaticIntField(type, stream));
    env->DeleteLocalRef(type);
    return !env->ExceptionCheck();
}

// Local, private, in-memory input channel. Text is never placed in the touch log/file queue.
int imeListener = -1, imePeer = -1;
std::string imePath;
constexpr size_t ImePacketLimit = 16384;
void CloseImePeer() { if (imePeer >= 0) close(imePeer); imePeer = -1; }
void CloseIme(JNIEnv*, jclass) {
    CloseImePeer();
    if (imeListener >= 0) close(imeListener);
    imeListener = -1;
    if (!imePath.empty()) unlink(imePath.c_str());
    imePath.clear();
}
jboolean OpenIme(JNIEnv* env, jclass, jstring path) {
    CloseIme(env, nullptr);
    const char* raw = env->GetStringUTFChars(path, nullptr);
    if (!raw) return false;
    std::string name(raw);
    env->ReleaseStringUTFChars(path, raw);
    sockaddr_un address{};
    const std::string suffix = "/a2oh-cloud-probe/guest-ime-" + std::to_string(getpid());
    if (name.size() >= sizeof(address.sun_path) || name.size() < suffix.size() ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0 ||
        name.find("/data/storage/") != 0 || name.find("..") != std::string::npos) return false;
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    struct stat old{};
    if (lstat(name.c_str(), &old) == 0 && (!S_ISSOCK(old.st_mode) || old.st_uid != getuid() || unlink(name.c_str()) != 0)) return false;
    imeListener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (imeListener < 0) return false;
    if (bind(imeListener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        CloseIme(env, nullptr); return false;
    }
    imePath = std::move(name);
    if (chmod(imePath.c_str(), 0600) != 0 || listen(imeListener, 1) != 0) {
        CloseIme(env, nullptr); return false;
    }
    return true;
}
bool AcceptIme() {
    if (imePeer >= 0) return true;
    if (imeListener < 0) return false;
    imePeer = accept4(imeListener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (imePeer < 0) return false;
    ucred peer{}; socklen_t size = sizeof(peer);
    if (getsockopt(imePeer, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != getuid()) {
        CloseImePeer(); return false;
    }
    std::printf("CLOUD: GUEST_IME_PEER_CONNECTED\n");
    return true;
}
jbyteArray ReceiveIme(JNIEnv* env, jclass) {
    if (!AcceptIme()) return nullptr;
    jbyte packet[ImePacketLimit];
    ssize_t size = recv(imePeer, packet, sizeof(packet), MSG_DONTWAIT | MSG_TRUNC);
    if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) CloseImePeer();
    if (size <= 0 || size > ssize_t(sizeof(packet))) return nullptr;
    jbyteArray value = env->NewByteArray(size);
    if (value) env->SetByteArrayRegion(value, 0, size, packet);
    return value;
}
jboolean SendIme(JNIEnv* env, jclass, jbyteArray data) {
    if (!data || !AcceptIme()) return false;
    jsize size = env->GetArrayLength(data);
    if (size <= 0 || size > jsize(ImePacketLimit)) return false;
    jbyte packet[ImePacketLimit];
    env->GetByteArrayRegion(data, 0, size, packet);
    if (env->ExceptionCheck()) return false;
    ssize_t written = send(imePeer, packet, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) CloseImePeer();
    return written == size;
}
#define METHOD(name, sig, fn) \
    { const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn) }
}  // namespace
bool RegisterGuestSockets(JNIEnv* env) {
    if (!InitializeNetworkConstants(env)) return false;
    jclass file = env->FindClass("java/io/FileDescriptor");
    if (!file)
        return false;
    descriptor = env->GetFieldID(file, "descriptor", "I");
    env->DeleteLocalRef(file);
    if (!descriptor)
        return false;
    const JNINativeMethod methods[] = {
        METHOD("socket", "(III)Ljava/io/FileDescriptor;", Socket),
        METHOD("accept", "(Ljava/io/FileDescriptor;Ljava/net/SocketAddress;)Ljava/io/FileDescriptor;", Accept),
        METHOD("listen", "(Ljava/io/FileDescriptor;I)V", Listen),
        METHOD("socketpair", "(IIILjava/io/FileDescriptor;Ljava/io/FileDescriptor;)V", SocketPair),
        METHOD("getnameinfo", "(Ljava/net/InetAddress;I)Ljava/lang/String;", GetNameInfo),
        METHOD("getsockoptLinger", "(Ljava/io/FileDescriptor;II)Landroid/system/StructLinger;", GetLinger),
        METHOD("setsockoptLinger", "(Ljava/io/FileDescriptor;IILandroid/system/StructLinger;)V", SetLinger),
        METHOD("connect", "(Ljava/io/FileDescriptor;Ljava/net/InetAddress;I)V", ConnectAddress),
        METHOD("connect", "(Ljava/io/FileDescriptor;Ljava/net/SocketAddress;)V", ConnectSocket),
        METHOD("bind", "(Ljava/io/FileDescriptor;Ljava/net/InetAddress;I)V", BindAddress),
        METHOD("bind", "(Ljava/io/FileDescriptor;Ljava/net/SocketAddress;)V", BindSocket),
        METHOD("getsockname", "(Ljava/io/FileDescriptor;)Ljava/net/SocketAddress;", Name<false>),
        METHOD("getpeername", "(Ljava/io/FileDescriptor;)Ljava/net/SocketAddress;", Name<true>),
        METHOD("fcntlVoid", "(Ljava/io/FileDescriptor;I)I", FcntlVoid),
        METHOD("fcntlInt", "(Ljava/io/FileDescriptor;II)I", FcntlInt),
        METHOD("getsockoptInt", "(Ljava/io/FileDescriptor;II)I", GetInt),
        METHOD("getsockoptByte", "(Ljava/io/FileDescriptor;II)I", GetInt),
        METHOD("setsockoptInt", "(Ljava/io/FileDescriptor;III)V", SetInt),
        METHOD("setsockoptByte", "(Ljava/io/FileDescriptor;III)V", SetInt),
        METHOD("setsockoptTimeval", "(Ljava/io/FileDescriptor;IILandroid/system/StructTimeval;)V",
               SetTimeval),
        METHOD("getsockoptTimeval", "(Ljava/io/FileDescriptor;II)Landroid/system/StructTimeval;", GetTimeval),
        METHOD("shutdown", "(Ljava/io/FileDescriptor;I)V", Shutdown),
        METHOD("poll", "([Landroid/system/StructPollfd;I)I", Poll),
        METHOD("recvfromBytes",
               "(Ljava/io/FileDescriptor;Ljava/lang/Object;IIILjava/net/InetSocketAddress;)I", Receive),
        METHOD("sendtoBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;IIILjava/net/InetAddress;I)I",
               SendIp),
        METHOD("sendtoBytes", "(Ljava/io/FileDescriptor;Ljava/lang/Object;IIILjava/net/SocketAddress;)I",
               SendSocket)};
    jclass type = env->FindClass("libcore/io/Linux");
    if (!type)
        return false;
    jint rc = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0]));
    env->DeleteLocalRef(type);
    if (rc != JNI_OK || env->ExceptionCheck()) return false;
    const JNINativeMethod input[] = {METHOD("socketRead0", "(Ljava/io/FileDescriptor;[BIII)I", StreamRead)};
    const JNINativeMethod output[] = {METHOD("socketWrite0", "(Ljava/io/FileDescriptor;[BII)V", StreamWrite)};
    type = env->FindClass("java/net/SocketInputStream");
    if (!type || env->RegisterNatives(type, input, 1) != JNI_OK) return false;
    env->DeleteLocalRef(type);
    type = env->FindClass("java/net/SocketOutputStream");
    if (!type || env->RegisterNatives(type, output, 1) != JNI_OK) return false;
    env->DeleteLocalRef(type);
    return true;
}
bool RegisterGuestIme(JNIEnv* env) {
    const JNINativeMethod imeMethods[] = {
        METHOD("openChannel", "(Ljava/lang/String;)Z", OpenIme),
        METHOD("receiveChannel", "()[B", ReceiveIme),
        METHOD("sendChannel", "([B)Z", SendIme),
        METHOD("closeChannel", "()V", CloseIme),
    };
    jclass type = env->FindClass("org/example/frameworkprobe/GuestImeBridge");
    if (!type) return false;
    jint rc = env->RegisterNatives(type, imeMethods, sizeof(imeMethods) / sizeof(imeMethods[0]));
    env->DeleteLocalRef(type);
    return rc == JNI_OK && !env->ExceptionCheck();
}
