#pragma once

#include "jni.h"
#include <native_drawing/drawing_canvas.h>
#include <native_drawing/drawing_font.h>
#include <memory>
#include <string>
#include <vector>

struct GuestTypeface;
using GuestTypefaceRef = std::shared_ptr<GuestTypeface>;

struct GuestTextStyle {
    GuestTypefaceRef typeface;
    std::shared_ptr<OH_Drawing_ShadowLayer> shadow;
    uint32_t argb = 0xff000000;
    jint flags = 0;
    jint blendMode = 3;
    jint textStyle = 0;
    jint textAlign = 0;
    jint hinting = 1;
    jfloat strokeWidth = 0;
    jfloat textSize = 12;
    jfloat textScaleX = 1;
    jfloat textSkewX = 0;
    jfloat letterSpacing = 0;
    jfloat wordSpacing = 0;
    jboolean elegantTextHeight = false;
    jint startHyphen = 0;
    jint endHyphen = 0;
};

bool RegisterGuestFonts(JNIEnv* env);
bool RegisterGuestTextLayout(JNIEnv* env);
GuestTextStyle GetGuestPaintTextStyle(jlong paint);
GuestTypefaceRef GetGuestTypeface(jlong handle);
OH_Drawing_Font_Metrics GuestFontMetrics(const GuestTextStyle& style);
float GuestTextAdvances(const GuestTextStyle& style, const std::u16string& text,
                        std::vector<float>* advances = nullptr);
struct GuestTextBounds {
    float left = 0, top = 0, right = 0, bottom = 0;
};
GuestTextBounds GuestGlyphBounds(const GuestTextStyle& style, const std::u16string& text);
bool GuestTextHasGlyph(const GuestTextStyle& style, const std::u16string& text);
void GuestDrawText(OH_Drawing_Canvas* canvas, const GuestTextStyle& style,
                   const std::u16string& text, float x, float baseline, bool rtl);

