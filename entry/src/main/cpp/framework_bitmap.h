#pragma once
#include "jni.h"
#include <native_drawing/drawing_bitmap.h>

bool RegisterGuestBitmapGraphics(JNIEnv* env);
OH_Drawing_Bitmap* GetGuestBitmapForDrawing(JNIEnv* env, jlong handle);

