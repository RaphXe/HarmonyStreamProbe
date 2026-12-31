#pragma once

#include <cstdint>

struct ALooper;
struct AChoreographer;
using GuestFrameCallback = void (*)(int64_t, void*);
using GuestRefreshCallback = void (*)(int64_t, void*);
using LooperCallback = int (*)(int, int, void*);
extern "C" {
AChoreographer* AChoreographer_getInstance();
void AChoreographer_postFrameCallback64(AChoreographer*, GuestFrameCallback, void*);
void AChoreographer_registerRefreshRateCallback(AChoreographer*, GuestRefreshCallback, void*);
void AChoreographer_unregisterRefreshRateCallback(AChoreographer*, GuestRefreshCallback, void*);
ALooper* ALooper_prepare(int options);
void ALooper_acquire(ALooper* looper);
void ALooper_wake(ALooper* looper);
int ALooper_pollOnce(int timeoutMillis, int* outFd, int* outEvents, void** outData);
void ALooper_release(ALooper* looper);
int ALooper_addFd(ALooper* looper, int fd, int ident, int events, LooperCallback callback, void* data);
int ALooper_removeFd(ALooper* looper, int fd);
int GuestLooperFd(ALooper* looper);
void DispatchGuestLooper(ALooper* looper);
}
