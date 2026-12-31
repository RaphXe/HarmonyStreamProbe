#include "framework_text.h"

#include <native_drawing/drawing_typeface.h>
#include <native_drawing/drawing_memory_stream.h>
#include <native_drawing/drawing_font_mgr.h>
#include <native_drawing/drawing_text_blob.h>
#include <native_drawing/drawing_brush.h>
#include <native_drawing/drawing_pen.h>
#include <native_drawing/drawing_rect.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

namespace {
template<typename T> T* Ptr(jlong value) { return reinterpret_cast<T*>(static_cast<uintptr_t>(value)); }
template<typename T> jlong Handle(T* value) { return static_cast<jlong>(reinterpret_cast<uintptr_t>(value)); }
void Throw(JNIEnv* env, const char* name, const char* what) {
    jclass type = env->FindClass(name);
    if (type) { env->ThrowNew(type, what); env->DeleteLocalRef(type); }
}
std::string Utf(JNIEnv* env, jstring input) {
    if (!input) return {};
    const char* value = env->GetStringUTFChars(input, nullptr);
    if (!value) return {};
    std::string out(value); env->ReleaseStringUTFChars(input, value); return out;
}
using NativeFace = std::shared_ptr<OH_Drawing_Typeface>;
using NativeFont = std::unique_ptr<OH_Drawing_Font, decltype(&OH_Drawing_FontDestroy)>;
using AxisList = std::map<uint32_t, float>;
struct Face {
    NativeFace handle;
    std::string path;
    AxisList axes;
    int weight;
    bool italic;
};
using FaceRef = std::shared_ptr<Face>;
using Family = std::vector<FaceRef>;
using FamilyRef = std::shared_ptr<Family>;
NativeFace NewFace(OH_Drawing_Typeface* native) {
    return NativeFace(native, OH_Drawing_TypefaceDestroy);
}
NativeFace WithAxes(NativeFace original, const AxisList& axes) {
    if (!original || axes.empty()) return original;
    auto arguments = std::unique_ptr<OH_Drawing_FontArguments, decltype(&OH_Drawing_FontArgumentsDestroy)>(
            OH_Drawing_FontArgumentsCreate(), OH_Drawing_FontArgumentsDestroy);
    if (!arguments) return {};
    for (auto [tag, value] : axes) {
        char label[5] = {char(tag >> 24), char(tag >> 16), char(tag >> 8), char(tag), 0};
        if (OH_Drawing_FontArgumentsAddVariation(arguments.get(), label, value) != OH_DRAWING_SUCCESS) return {};
    }
    auto altered = NewFace(OH_Drawing_TypefaceCreateFromCurrent(original.get(), arguments.get()));
    return altered;
}
}

struct GuestTypeface {
    std::vector<FamilyRef> families;
    int weight = 400;
    bool italic = false;
};

namespace {
GuestTypefaceRef defaultFace;
std::mutex defaultMutex;
std::map<std::string, GuestTypefaceRef> genericFaces;

template<typename Ref> void Release(void* handle) { delete static_cast<Ref*>(handle); }
jlong FontRelease() { return Handle(&Release<FaceRef>); }
jlong FamilyRelease() { return Handle(&Release<FamilyRef>); }
jlong TypefaceRelease() { return Handle(&Release<GuestTypefaceRef>); }

jlong FontBuilder(JNIEnv*, jclass) { return Handle(new AxisList()); }
void AddAxis(jlong builder, jint tag, jfloat value) { (*Ptr<AxisList>(builder))[uint32_t(tag)] = value; }
jlong BuildFont(JNIEnv* env, jclass, jlong builder, jobject buffer, jstring path, jint weight,
                jboolean italic, jint index) {
    std::unique_ptr<AxisList> axes(Ptr<AxisList>(builder));
    std::string file = Utf(env, path);
    NativeFace native;
    if (!file.empty()) native = NewFace(OH_Drawing_TypefaceCreateFromFile(file.c_str(), index));
    if (!native) {
        const void* data = env->GetDirectBufferAddress(buffer);
        const jlong size = env->GetDirectBufferCapacity(buffer);
        if (data && size > 0 && size <= 256 * 1024 * 1024) {
            OH_Drawing_MemoryStream* stream = OH_Drawing_MemoryStreamCreate(data, size, true);
            if (stream) native = NewFace(OH_Drawing_TypefaceCreateFromStream(stream, index));
        }
    }
    native = WithAxes(native, *axes);
    if (!native) { Throw(env, "java/io/IOException", "HarmonyOS could not open the guest font"); return 0; }
    auto face = std::make_shared<Face>(Face{std::move(native), file, *axes, weight, bool(italic)});
    std::printf("CLOUD: TYPEFACE_FONT_LOADED path=%s weight=%d italic=%d\n", file.c_str(), weight, italic);
    return Handle(new FaceRef(std::move(face)));
}

jlong FamilyBuilder(JNIEnv*, jclass) { return Handle(new Family()); }
void AddFont(jlong builder, jlong face) { Ptr<Family>(builder)->push_back(*Ptr<FaceRef>(face)); }
jlong BuildFamily(JNIEnv* env, jclass, jlong builder, jstring, jint, jboolean) {
    std::unique_ptr<Family> family(Ptr<Family>(builder));
    if (family->empty()) { Throw(env, "java/lang/IllegalArgumentException", "Empty guest font family"); return 0; }
    return Handle(new FamilyRef(std::move(family)));
}
jlong FromFamilies(JNIEnv* env, jclass, jlongArray array, jint weight, jint italic) {
    auto typeface = std::make_shared<GuestTypeface>();
    std::vector<jlong> handles(env->GetArrayLength(array));
    env->GetLongArrayRegion(array, 0, handles.size(), handles.data());
    if (env->ExceptionCheck()) return 0;
    for (auto handle : handles) if (handle) typeface->families.push_back(*Ptr<FamilyRef>(handle));
    if (typeface->families.empty() || typeface->families.front()->empty()) {
        Throw(env, "java/lang/IllegalArgumentException", "Guest Typeface has no primary font"); return 0;
    }
    const auto& first = typeface->families.front()->front();
    typeface->weight = weight < 0 ? first->weight : weight;
    typeface->italic = italic < 0 ? first->italic : italic != 0;
    return Handle(new GuestTypefaceRef(std::move(typeface)));
}
jlong Styled(jlong handle, int weight, bool italic) {
    auto original = GetGuestTypeface(handle);
    if (!original) return 0;
    auto result = std::make_shared<GuestTypeface>(*original);
    result->weight = std::clamp(weight, 1, 1000);
    result->italic = italic;
    return Handle(new GuestTypefaceRef(std::move(result)));
}
jlong CreateStyled(JNIEnv*, jclass, jlong handle, jint style) { return Styled(handle, (style & 1) ? 700 : 400, style & 2); }
jlong CreateExact(JNIEnv*, jclass, jlong handle, jint weight, jboolean italic) { return Styled(handle, weight, italic); }
jlong CreateAlias(JNIEnv*, jclass, jlong handle, jint weight) {
    auto typeface = GetGuestTypeface(handle); return typeface ? Styled(handle, weight, typeface->italic) : 0;
}
void SetDefault(jlong handle) { std::lock_guard<std::mutex> lock(defaultMutex); defaultFace = *Ptr<GuestTypefaceRef>(handle); }
jint GetStyle(jlong handle) { auto face = GetGuestTypeface(handle); return face ? (face->weight >= 600 ? 1 : 0) | (face->italic ? 2 : 0) : 0; }
jint GetWeight(jlong handle) { auto face = GetGuestTypeface(handle); return face ? face->weight : 400; }
void RegisterGeneric(JNIEnv* env, jclass, jstring name, jlong handle) {
    std::string family = Utf(env, name);
    auto face = GetGuestTypeface(handle);
    std::lock_guard<std::mutex> lock(defaultMutex);
    genericFaces[family] = std::move(face);
}

FaceRef BestFace(const Family& family, int weight, bool italic) {
    FaceRef best;
    int score = 100000;
    for (const auto& face : family) {
        int candidate = std::abs(face->weight - weight) + (face->italic != italic ? 1000 : 0);
        if (candidate < score) { best = face; score = candidate; }
    }
    return best;
}

NativeFont MakeFont(const GuestTextStyle& style, const GuestTypeface& typeface, const FaceRef& face) {
    NativeFont font(OH_Drawing_FontCreate(), OH_Drawing_FontDestroy);
    if (!font) return font;
    if (face && face->handle) OH_Drawing_FontSetTypeface(font.get(), face->handle.get());
    OH_Drawing_FontSetTextSize(font.get(), std::max(0.f, style.textSize));
    OH_Drawing_FontSetHinting(font.get(), style.hinting ? FONT_HINTING_NORMAL : FONT_HINTING_NONE);
    OH_Drawing_FontSetScaleX(font.get(), style.textScaleX);
    OH_Drawing_FontSetTextSkewX(font.get(), style.textSkewX + (typeface.italic && face && !face->italic ? -0.25f : 0));
    OH_Drawing_FontSetFakeBoldText(font.get(), (style.flags & 0x20) || (typeface.weight >= 600 && face && face->weight < 600));
    return font;
}

struct Glyph {
    NativeFont font{nullptr, OH_Drawing_FontDestroy};
    uint16_t id = 0;
    size_t offset = 0;
    float advance = 0;
};

std::vector<Glyph> Glyphs(const GuestTextStyle& style, const std::u16string& text) {
    auto typeface = style.typeface ? style.typeface : GetGuestTypeface(0);
    if (!typeface) return {};
    std::vector<Glyph> result;
    for (size_t offset = 0; offset < text.size();) {
        uint32_t codepoint = text[offset];
        size_t units = 1;
        if (codepoint >= 0xd800 && codepoint <= 0xdbff && offset + 1 < text.size() &&
                text[offset + 1] >= 0xdc00 && text[offset + 1] <= 0xdfff) {
            codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (text[offset + 1] - 0xdc00); units = 2;
        }
        Glyph glyph;
        glyph.offset = offset;
        for (const auto& family : typeface->families) {
            auto font = MakeFont(style, *typeface, BestFace(*family, typeface->weight, typeface->italic));
            if (!font) continue;
            uint16_t id = 0;
            OH_Drawing_FontTextToGlyphs(font.get(), &codepoint, sizeof(codepoint), TEXT_ENCODING_UTF32, &id, 1);
            if (id || !glyph.font) { glyph.font = std::move(font); glyph.id = id; }
            if (id) break;
        }
        if (glyph.font && codepoint != '\n' && codepoint != '\r') {
            OH_Drawing_FontGetWidths(glyph.font.get(), &glyph.id, 1, &glyph.advance);
            glyph.advance += style.letterSpacing * style.textSize + (codepoint == ' ' ? style.wordSpacing : 0);
        }
        result.push_back(std::move(glyph));
        offset += units;
    }
    return result;
}

template<size_t Count> bool Register(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[Count]) {
    jclass type = env->FindClass(name);
    if (!type) return false;
    bool ok = env->RegisterNatives(type, methods, Count) == JNI_OK;
    env->DeleteLocalRef(type); return ok;
}
#define METHOD(name, signature, function) {name, signature, reinterpret_cast<void*>(function)}
}

GuestTypefaceRef GetGuestTypeface(jlong handle) {
    if (handle) return *Ptr<GuestTypefaceRef>(handle);
    std::lock_guard<std::mutex> lock(defaultMutex);
    return defaultFace;
}

OH_Drawing_Font_Metrics GuestFontMetrics(const GuestTextStyle& style) {
    OH_Drawing_Font_Metrics metrics{};
    auto face = style.typeface ? style.typeface : GetGuestTypeface(0);
    if (face && !face->families.empty()) {
        auto font = MakeFont(style, *face, BestFace(*face->families.front(), face->weight, face->italic));
        if (font) OH_Drawing_FontGetMetrics(font.get(), &metrics);
    }
    if (style.elegantTextHeight) {
        // Android's elegant metrics reserve more vertical space for tall scripts.
        metrics.top = std::min(metrics.top, -2.5f * style.textSize);
        metrics.ascent = std::min(metrics.ascent, -1.9f * style.textSize);
        metrics.descent = std::max(metrics.descent, 0.5f * style.textSize);
        metrics.bottom = std::max(metrics.bottom, 1.0f * style.textSize);
    }
    return metrics;
}

float GuestTextAdvances(const GuestTextStyle& style, const std::u16string& text, std::vector<float>* advances) {
    if (advances) advances->assign(text.size(), 0);
    float width = 0;
    for (auto& glyph : Glyphs(style, text)) {
        if (advances) (*advances)[glyph.offset] = glyph.advance;
        width += glyph.advance;
    }
    return width;
}

GuestTextBounds GuestGlyphBounds(const GuestTextStyle& style, const std::u16string& text) {
    GuestTextBounds bounds;
    bool hasBounds = false;
    float x = 0;
    auto array = std::unique_ptr<OH_Drawing_Array, decltype(&OH_Drawing_RectDestroyArray)>(
        OH_Drawing_RectCreateArray(1), OH_Drawing_RectDestroyArray);
    if (!array) return bounds;
    for (const auto& glyph : Glyphs(style, text)) {
        OH_Drawing_Rect* rect = nullptr;
        if (glyph.font && OH_Drawing_FontGetBounds(glyph.font.get(), &glyph.id, 1, array.get()) == 0 &&
            OH_Drawing_RectGetArrayElement(array.get(), 0, &rect) == 0 && rect &&
            OH_Drawing_RectGetWidth(rect) > 0 && OH_Drawing_RectGetHeight(rect) > 0) {
            GuestTextBounds current{x + OH_Drawing_RectGetLeft(rect), OH_Drawing_RectGetTop(rect),
                x + OH_Drawing_RectGetRight(rect), OH_Drawing_RectGetBottom(rect)};
            if (!hasBounds) { bounds = current; hasBounds = true; }
            else {
                bounds.left = std::min(bounds.left, current.left);
                bounds.top = std::min(bounds.top, current.top);
                bounds.right = std::max(bounds.right, current.right);
                bounds.bottom = std::max(bounds.bottom, current.bottom);
            }
        }
        x += glyph.advance;
    }
    return bounds;
}

bool GuestTextHasGlyph(const GuestTextStyle& style, const std::u16string& text) {
    auto glyphs = Glyphs(style, text);
    return glyphs.size() == 1 && glyphs.front().font && glyphs.front().id != 0;
}

void GuestDrawText(OH_Drawing_Canvas* canvas, const GuestTextStyle& style, const std::u16string& text,
                   float x, float baseline, bool rtl) {
    auto glyphs = Glyphs(style, text);
    float width = 0;
    for (const auto& item : glyphs) width += item.advance;
    if (style.textAlign == 1) x -= width / 2;
    else if (style.textAlign == 2) x -= width;
    auto brush = std::unique_ptr<OH_Drawing_Brush, decltype(&OH_Drawing_BrushDestroy)>(OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    auto pen = std::unique_ptr<OH_Drawing_Pen, decltype(&OH_Drawing_PenDestroy)>(OH_Drawing_PenCreate(), OH_Drawing_PenDestroy);
    if (style.textStyle != 1) {
        OH_Drawing_BrushSetColor(brush.get(), style.argb); OH_Drawing_BrushSetAntiAlias(brush.get(), true);
        OH_Drawing_BrushSetBlendMode(brush.get(), static_cast<OH_Drawing_BlendMode>(style.blendMode));
        if (style.shadow) OH_Drawing_BrushSetShadowLayer(brush.get(), style.shadow.get());
        OH_Drawing_CanvasAttachBrush(canvas, brush.get());
    }
    if (style.textStyle != 0) {
        OH_Drawing_PenSetColor(pen.get(), style.argb); OH_Drawing_PenSetAntiAlias(pen.get(), true);
        OH_Drawing_PenSetWidth(pen.get(), style.strokeWidth);
        if (style.shadow) OH_Drawing_PenSetShadowLayer(pen.get(), style.shadow.get());
        OH_Drawing_CanvasAttachPen(canvas, pen.get());
    }
    if (rtl) std::reverse(glyphs.begin(), glyphs.end());
    for (const auto& glyph : glyphs) {
        if (glyph.font) {
            auto blob = std::unique_ptr<OH_Drawing_TextBlob, decltype(&OH_Drawing_TextBlobDestroy)>(
                OH_Drawing_TextBlobCreateFromText(&glyph.id, sizeof(glyph.id), glyph.font.get(), TEXT_ENCODING_GLYPH_ID), OH_Drawing_TextBlobDestroy);
            if (blob) OH_Drawing_CanvasDrawTextBlob(canvas, blob.get(), x, baseline);
        }
        x += glyph.advance;
    }
    if (style.textStyle != 0) OH_Drawing_CanvasDetachPen(canvas);
    if (style.textStyle != 1) OH_Drawing_CanvasDetachBrush(canvas);
}

bool RegisterGuestFonts(JNIEnv* env) {
    const JNINativeMethod fonts[] = {
        METHOD("nInitBuilder", "()J", FontBuilder), METHOD("nAddAxis", "(JIF)V", AddAxis),
        METHOD("nBuild", "(JLjava/nio/ByteBuffer;Ljava/lang/String;IZI)J", BuildFont),
        METHOD("nGetReleaseNativeFont", "()J", FontRelease),
    };
    const JNINativeMethod families[] = {
        METHOD("nInitBuilder", "()J", FamilyBuilder), METHOD("nAddFont", "(JJ)V", AddFont),
        METHOD("nBuild", "(JLjava/lang/String;IZ)J", BuildFamily), METHOD("nGetReleaseNativeFamily", "()J", FamilyRelease),
    };
    const JNINativeMethod typeface[] = {
        METHOD("nativeCreateFromArray", "([JII)J", FromFamilies),
        METHOD("nativeCreateFromTypeface", "(JI)J", CreateStyled),
        METHOD("nativeCreateFromTypefaceWithExactStyle", "(JIZ)J", CreateExact),
        METHOD("nativeCreateWeightAlias", "(JI)J", CreateAlias),
        METHOD("nativeSetDefault", "(J)V", SetDefault), METHOD("nativeGetStyle", "(J)I", GetStyle),
        METHOD("nativeGetWeight", "(J)I", GetWeight), METHOD("nativeGetReleaseFunc", "()J", TypefaceRelease),
        METHOD("nativeRegisterGenericFamily", "(Ljava/lang/String;J)V", RegisterGeneric),
    };
    return Register(env,"android/graphics/fonts/Font$Builder",fonts)
        && Register(env,"android/graphics/fonts/FontFamily$Builder",families)
        && Register(env,"android/graphics/Typeface",typeface);
}
