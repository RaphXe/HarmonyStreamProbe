#include <cstdio>
#include "guest_window.h"
#include <atomic>

namespace {
std::atomic<WindowFactory> createWindow{nullptr};
}

extern "C" void RegisterGuestWindowFactory(WindowFactory factory)
{
    createWindow.store(factory);
}

extern "C" OHNativeWindow* ANativeWindow_fromSurface(JNIEnv* env, jobject surface)
{
    std::puts("CLOUD: SURFACE_LOOKUP_ENTER");
    auto factory = createWindow.load();
    return factory && surface ? factory(env, surface) : nullptr;
}

extern "C" void ANativeWindow_release(OHNativeWindow* window)
{
    if (window) OH_NativeWindow_NativeObjectUnreference(window);
}

namespace {
std::atomic<VideoTarget> redirectVideo{nullptr};
}
extern "C" void RegisterVideoTarget(VideoTarget target)
{
    redirectVideo.store(target);
}
extern "C" OHNativeWindow* RedirectVideoOutput(OHNativeWindow* producer, bool bind)
{
    auto redirect = redirectVideo.load();
    return redirect ? redirect(producer, bind) : nullptr;
}
