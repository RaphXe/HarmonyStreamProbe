#pragma once

#include "framework_text.h"

// Preferred callback cadence for the visible guest surfaces. Zero releases the hint.
int GuestSurfaceRateHint();
#include <native_drawing/drawing_path.h>
#include <native_drawing/drawing_path_effect.h>
#include <native_drawing/drawing_shader_effect.h>

struct SolidPaint : GuestTextStyle {
    jint localeId = 0;
    jfloat strokeMiter = 4.0f;
    jint strokeCap = 0;  // BUTT
    jint strokeJoin = 0; // MITER
    std::shared_ptr<OH_Drawing_ShaderEffect> shader;
    std::shared_ptr<OH_Drawing_ColorFilter> colorFilter;
    std::shared_ptr<OH_Drawing_PathEffect> pathEffect;
};

// Borrowed for the duration of the calling Canvas operation.
OH_Drawing_Path* GetGuestPathForDrawing(jlong handle);
