#include "guest_looper.h"
#include <native_vsync/native_vsync.h>
#include <window_manager/oh_display_manager.h>
#include <algorithm>
#include <cstdio>
#include <vector>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unordered_map>
#include <unistd.h>


// Host VSync callbacks can run after the guest thread exits. Pass an opaque
// ticket, never a guest object pointer, across that asynchronous boundary.
namespace {
std::mutex frameLock;
std::unordered_map<uintptr_t, AChoreographer*> pendingFrames;
uintptr_t nextTicket = 0;
struct GuestCallback {
    void (*invoke)(int64_t, void*);
    void* data;
};
}

struct AChoreographer {
    OH_NativeVSync* receiver = nullptr;
    int frameFd = -1;
    uintptr_t ticket = 0;
    int64_t timestamp = 0;
    int64_t period = 0;
    std::vector<GuestCallback> frames;
    std::vector<GuestCallback> listeners;
    bool reported = false;

    ~AChoreographer()
    {
        {
            std::lock_guard<std::mutex> lock(frameLock);
            if (ticket) pendingFrames.erase(ticket);
        }
        if (receiver) OH_NativeVSync_Destroy(receiver);
        if (frameFd >= 0) close(frameFd);
    }
};

namespace {
void FrameReady(long long nanos, void* context)
{
    std::lock_guard<std::mutex> lock(frameLock);
    auto found = pendingFrames.find(reinterpret_cast<uintptr_t>(context));
    if (found == pendingFrames.end()) return;
    auto& choreographer = *found->second;
    pendingFrames.erase(found);
    choreographer.timestamp = nanos;
    const uint64_t ready = 1;
    while (write(choreographer.frameFd, &ready, sizeof(ready)) < 0 && errno == EINTR) {}
}

void RequestFrame(AChoreographer& choreographer)
{
    if (choreographer.ticket) return;
    {
        std::lock_guard<std::mutex> lock(frameLock);
        choreographer.ticket = ++nextTicket;
        pendingFrames.emplace(choreographer.ticket, &choreographer);
    }
    if (OH_NativeVSync_RequestFrame(choreographer.receiver, FrameReady,
            reinterpret_cast<void*>(choreographer.ticket)) != 0) {
        std::lock_guard<std::mutex> lock(frameLock);
        pendingFrames.erase(choreographer.ticket);
        choreographer.ticket = 0;
        std::puts("CLOUD: NDK_VSYNC_REQUEST_FAILED");
    }
}

int DispatchFrame(int fd, int, void* data)
{
    auto& choreographer = *static_cast<AChoreographer*>(data);
    uint64_t signal;
    ssize_t count;
    do { count = read(fd, &signal, sizeof(signal)); } while (count < 0 && errno == EINTR);
    if (count != sizeof(signal)) return 1;
    int64_t timestamp;
    {
        std::lock_guard<std::mutex> lock(frameLock);
        timestamp = choreographer.timestamp;
        choreographer.ticket = 0;
    }
    // Snapshot before callbacks. A repost from the SDK belongs to the next VSync.
    std::vector<GuestCallback> batch;
    batch.swap(choreographer.frames);
    long long period = 0;
    if (OH_NativeVSync_GetPeriod(choreographer.receiver, &period) != 0 || period <= 0) {
        uint32_t hz = 0;
        if (OH_NativeDisplayManager_GetDefaultDisplayRefreshRate(&hz) == 0 && hz)
            period = 1000000000LL / hz;
    }
    if (period > 0 && period != choreographer.period) {
        choreographer.period = period;
        const auto listeners = choreographer.listeners;
        for (const auto& listener : listeners) listener.invoke(period, listener.data);
    }
    if (!batch.empty() && !choreographer.reported) {
        choreographer.reported = true;
        std::puts("CLOUD: NDK_VSYNC_FRAME_DISPATCH");
    }
    for (const auto& item : batch) item.invoke(timestamp, item.data);
    return 1;
}
}


// The guest SDK registers NDK callbacks on the thread running the Java message queue.
struct ALooper {
    struct Registration {
        LooperCallback callback;
        void* data;
        uint32_t generation;
    };
    int pollFd = epoll_create1(EPOLL_CLOEXEC);
    int wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ALooper() {
        epoll_event event{};
        event.events = EPOLLIN;
        // Generation zero belongs to the wake event, never to a registered callback.
        if (pollFd >= 0 && (wakeFd < 0 || epoll_ctl(pollFd, EPOLL_CTL_ADD, wakeFd, &event) < 0)) {
            close(pollFd);
            pollFd = -1;
        }
    }
    std::unique_ptr<AChoreographer> choreographer;
    std::atomic<unsigned> references{1};
    std::mutex mutex;
    std::unordered_map<int, Registration> listeners;
    uint32_t generation = 0;
    ~ALooper() {
        if (pollFd >= 0) close(pollFd);
        if (wakeFd >= 0) close(wakeFd);
    }
};

void ALooper_acquire(ALooper* looper) { ++looper->references; }
static void DropLooperReference(ALooper* looper)
{
    if (--looper->references == 0) delete looper;
}

static thread_local std::unique_ptr<ALooper, decltype(&DropLooperReference)> current(nullptr, DropLooperReference);

void ALooper_release(ALooper* looper)
{
    // Some NDK callers release the borrowed result of prepare() at thread exit.
    // The TLS owner must remain valid until its destructor runs.
    if (looper && (looper != current.get() || looper->references.load() > 1)) DropLooperReference(looper);
}

ALooper* ALooper_prepare(int)
{
    if (!current) {
        current.reset(new (std::nothrow) ALooper());
        if (current && current->pollFd < 0) current.reset();
    }
    return current.get();
}

int GuestLooperFd(ALooper* looper) { return looper->pollFd; }

int ALooper_addFd(ALooper* looper, int fd, int, int events, LooperCallback callback, void* data)
{
    if (!looper || fd < 0 || !callback) return -1;
    std::lock_guard<std::mutex> lock(looper->mutex);
    epoll_event event{};
    if (events & 1) event.events |= EPOLLIN;
    if (events & 2) event.events |= EPOLLOUT;
    const uint32_t generation = ++looper->generation;
    event.data.u64 = (uint64_t(generation) << 32) | uint32_t(fd);
    if (epoll_ctl(looper->pollFd, EPOLL_CTL_ADD, fd, &event) < 0 &&
        (errno != EEXIST || epoll_ctl(looper->pollFd, EPOLL_CTL_MOD, fd, &event) < 0)) return -1;
    looper->listeners[fd] = {callback, data, generation};
    return 1;
}

static int RemoveListener(ALooper* looper, int fd, uint32_t generation, bool checkGeneration)
{
    std::lock_guard<std::mutex> lock(looper->mutex);
    auto listener = looper->listeners.find(fd);
    if (listener == looper->listeners.end() ||
        (checkGeneration && listener->second.generation != generation)) return 0;
    if (epoll_ctl(looper->pollFd, EPOLL_CTL_DEL, fd, nullptr) < 0 && errno != ENOENT && errno != EBADF) return -1;
    looper->listeners.erase(listener);
    return 1;
}

int ALooper_removeFd(ALooper* looper, int fd)
{
    return looper ? RemoveListener(looper, fd, 0, false) : -1;
}

void ALooper_wake(ALooper* looper)
{
    if (!looper) return;
    const uint64_t message = 1;
    while (write(looper->wakeFd, &message, sizeof(message)) < 0 && errno == EINTR) {}
}

static int Poll(ALooper* looper, int timeout)
{
    epoll_event ready[16];
    const int count = epoll_wait(looper->pollFd, ready, 16, timeout);
    if (count < 0) return errno == EINTR ? -1 : -4;
    if (!count) return -3;
    bool dispatched = false;
    for (int i = 0; i < count; ++i) {
        if (!ready[i].data.u64) {
            uint64_t message;
            while (read(looper->wakeFd, &message, sizeof(message)) < 0 && errno == EINTR) {}
            continue;
        }
        const int fd = static_cast<int>(ready[i].data.u64);
        ALooper::Registration registration;
        {
            std::lock_guard<std::mutex> lock(looper->mutex);
            auto listener = looper->listeners.find(fd);
            if (listener == looper->listeners.end() ||
                listener->second.generation != (ready[i].data.u64 >> 32)) continue;
            registration = listener->second;
        }
        int events = 0;
        if (ready[i].events & EPOLLIN) events |= 1;
        if (ready[i].events & EPOLLOUT) events |= 2;
        if (ready[i].events & EPOLLERR) events |= 4;
        if (ready[i].events & EPOLLHUP) events |= 8;
        dispatched = true;
        if (!registration.callback(fd, events, registration.data)) {
            RemoveListener(looper, fd, registration.generation, true);
        }
    }
    return dispatched ? -2 : -1;
}

void DispatchGuestLooper(ALooper* looper) { Poll(looper, 0); }

int ALooper_pollOnce(int timeoutMillis, int* outFd, int* outEvents, void** outData)
{
    if (outFd) *outFd = -1;
    if (outEvents) *outEvents = 0;
    if (outData) *outData = nullptr;
    return current ? Poll(current.get(), timeoutMillis) : -4;
}

AChoreographer* AChoreographer_getInstance()
{
    if (!current) return nullptr;
    if (!current->choreographer) {
        auto instance = std::make_unique<AChoreographer>();
        constexpr char name[] = "a2oh-ndk-vsync";
        instance->receiver = OH_NativeVSync_Create(name, sizeof(name) - 1);
        instance->frameFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (!instance->receiver || instance->frameFd < 0 ||
            ALooper_addFd(current.get(), instance->frameFd, -1, 1, DispatchFrame, instance.get()) != 1) {
            std::puts("CLOUD: NDK_VSYNC_CREATE_FAILED");
            return nullptr;
        }
        current->choreographer = std::move(instance);
        std::puts("CLOUD: NDK_VSYNC_READY");
    }
    return current->choreographer.get();
}

void AChoreographer_postFrameCallback64(AChoreographer* owner, GuestFrameCallback callback, void* data)
{
    if (!owner || !callback) return;
    owner->frames.push_back({callback, data});
    RequestFrame(*owner);
}

void AChoreographer_registerRefreshRateCallback(AChoreographer* owner, GuestRefreshCallback callback, void* data)
{
    if (!owner || !callback) return;
    for (const auto& listener : owner->listeners)
        if (listener.invoke == callback && listener.data == data) return;
    owner->listeners.push_back({callback, data});
    owner->period = 0;
    RequestFrame(*owner);
}

void AChoreographer_unregisterRefreshRateCallback(AChoreographer* owner, GuestRefreshCallback callback, void* data)
{
    if (!owner) return;
    auto& listeners = owner->listeners;
    listeners.erase(std::remove_if(listeners.begin(), listeners.end(), [=](const GuestCallback& item) {
        return item.invoke == callback && item.data == data;
    }), listeners.end());
}

