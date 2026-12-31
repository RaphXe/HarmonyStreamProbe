#pragma once

#include "jni.h"
#include <native_image/native_image.h>
#include <native_window/external_window.h>

using WindowFactory = OHNativeWindow* (*)(JNIEnv*, jobject);
extern "C" void RegisterGuestWindowFactory(WindowFactory factory);

// Ask the owner of the Surface to select a producer only at codec binding time.
// On success the returned window has one reference for the decoder bridge.
using VideoTarget = OHNativeWindow* (*)(OHNativeWindow*, bool);
extern "C" void RegisterVideoTarget(VideoTarget target);
extern "C" OHNativeWindow* RedirectVideoOutput(OHNativeWindow* producer, bool bind);
