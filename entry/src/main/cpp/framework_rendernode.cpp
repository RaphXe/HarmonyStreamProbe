#include "jni.h"
#include "framework_graphics.h"
#include <native_drawing/drawing_matrix.h>
#include <native_drawing/drawing_region.h>
#include <native_drawing/drawing_rect.h>
#include <native_drawing/drawing_path.h>
#include <native_drawing/drawing_round_rect.h>

#include <cstdint>
#include <utility>
#include <memory>
#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace {
// The software renderer needs the View properties even when no GPU display list exists.
struct Node {
    jint left = 0, top = 0, right = 0, bottom = 0;
    jfloat alpha = 1, scaleX = 1, scaleY = 1, tx = 0, ty = 0, tz = 0;
    jfloat rotation = 0, rotationX = 0, rotationY = 0, elevation = 0;
    jfloat pivotX = 0, pivotY = 0, cameraDistance = 8;
    jboolean explicitPivot = false, clipToBounds = true, clipToOutline = false;
    jboolean overlapping = true, forceDark = true, projectBackwards = false, projectionReceiver = false;
    // RenderNode keeps the compositing attributes after the original Paint is released.
    uint32_t layerAlpha = 255;
    jint layerBlendMode = 3;
    std::shared_ptr<OH_Drawing_ColorFilter> layerFilter;
    jint layerType = 0, ambientShadow = 0xff000000, spotShadow = 0xff000000;
    // Outline metadata is retained for the software View path. GPU shadow rendering is absent.
    jint outlineKind = 0, outlineLeft = 0, outlineTop = 0, outlineRight = 0, outlineBottom = 0;
    jfloat outlineRadius = 0, outlineAlpha = 0;
    std::shared_ptr<OH_Drawing_Path> outlinePath;
};

Node& Get(jlong ptr) { return *reinterpret_cast<Node*>(static_cast<uintptr_t>(ptr)); }
jlong Create(JNIEnv*, jclass, jstring) { return reinterpret_cast<jlong>(new Node()); }
void Delete(void* ptr) { delete static_cast<Node*>(ptr); }
jlong Finalizer(JNIEnv*, jclass) { return reinterpret_cast<jlong>(&Delete); }

template<typename T, T Node::*Field> jboolean Set(jlong ptr, T value) {
    return std::exchange(Get(ptr).*Field, value) != value;
}
template<typename T, T Node::*Field> T Read(jlong ptr) { return Get(ptr).*Field; }

jboolean SetLayerPaint(jlong ptr, jlong paintPtr) {
    auto& node = Get(ptr);
    const auto* paint = reinterpret_cast<const SolidPaint*>(paintPtr);
    const uint32_t alpha = paint ? paint->argb >> 24 : 255;
    const jint blend = paint ? paint->blendMode : 3;
    const auto filter = paint ? paint->colorFilter : nullptr;
    const bool changed = node.layerAlpha != alpha || node.layerBlendMode != blend || node.layerFilter != filter;
    node.layerAlpha = alpha;
    node.layerBlendMode = blend;
    node.layerFilter = filter;
    return changed;
}

jboolean Bounds(jlong ptr, jint left, jint top, jint right, jint bottom) {
    auto& n = Get(ptr);
    auto changed = n.left != left || n.top != top || n.right != right || n.bottom != bottom;
    n.left = left; n.top = top; n.right = right; n.bottom = bottom;
    return changed;
}
jint Width(jlong ptr) { auto& n = Get(ptr); return n.right - n.left; }
jint Height(jlong ptr) { auto& n = Get(ptr); return n.bottom - n.top; }
jboolean OffsetX(jlong ptr, jint offset) { auto& n = Get(ptr); n.left += offset; n.right += offset; return offset != 0; }
jboolean OffsetY(jlong ptr, jint offset) { auto& n = Get(ptr); n.top += offset; n.bottom += offset; return offset != 0; }
jboolean Identity(jlong ptr) {
    auto& n = Get(ptr);
    return n.tx == 0 && n.ty == 0 && n.rotation == 0 && n.rotationX == 0 && n.rotationY == 0
            && n.scaleX == 1 && n.scaleY == 1;
}
jboolean Valid(jlong) { return false; } // Software-only nodes have no hardware display list.
void RequestPositionUpdates(JNIEnv*, jclass, jlong, jobject) {
    // SurfaceView registers even for software windows. Its UI-thread layout handles
    // those positions; there are no RenderThread display-list positions to report.
}
void SetDisplayList(JNIEnv* env, jclass, jlong, jlong displayList) {
    if (displayList != 0) {
        env->ThrowNew(env->FindClass("java/lang/UnsupportedOperationException"),
                      "Guest RenderNode supports software drawing only");
    }
}
jlong UniqueId(jlong ptr) { return ptr; }
jboolean SetPivotX(jlong ptr, jfloat value) { auto& n = Get(ptr); bool changed = !n.explicitPivot || n.pivotX != value; n.explicitPivot = true; n.pivotX = value; return changed; }
jboolean SetPivotY(jlong ptr, jfloat value) { auto& n = Get(ptr); bool changed = !n.explicitPivot || n.pivotY != value; n.explicitPivot = true; n.pivotY = value; return changed; }
jboolean ResetPivot(jlong ptr) { return std::exchange(Get(ptr).explicitPivot, jboolean(false)); }
jfloat PivotX(jlong ptr) { auto& n = Get(ptr); return n.explicitPivot ? n.pivotX : Width(ptr) * .5f; }
jfloat PivotY(jlong ptr) { auto& n = Get(ptr); return n.explicitPivot ? n.pivotY : Height(ptr) * .5f; }
jboolean OutlineNone(jlong ptr) {
    auto& n = Get(ptr); n.outlinePath.reset(); n.outlineAlpha = 0; return std::exchange(n.outlineKind, 0) != 0;
}
jboolean OutlineEmpty(jlong ptr) {
    auto& n = Get(ptr); n.outlinePath.reset(); n.outlineAlpha = 0; return std::exchange(n.outlineKind, 1) != 1;
}
jboolean OutlineRoundRect(jlong ptr, jint l, jint t, jint r, jint b, jfloat radius, jfloat alpha) {
    auto& n = Get(ptr);
    bool changed = n.outlineKind != 2 || n.outlineLeft != l || n.outlineTop != t || n.outlineRight != r ||
            n.outlineBottom != b || n.outlineRadius != radius || n.outlineAlpha != alpha;
    n.outlineKind = 2; n.outlineLeft = l; n.outlineTop = t; n.outlineRight = r; n.outlineBottom = b;
    n.outlineRadius = radius; n.outlineAlpha = alpha; n.outlinePath.reset(); return changed;
}
jboolean HasShadow(jlong ptr) {
    auto& n = Get(ptr); return n.outlineKind >= 2 && n.outlineAlpha > 0 && n.elevation + n.tz > 0;
}

OH_Drawing_Matrix* Matrix(jlong p) { return reinterpret_cast<OH_Drawing_Matrix*>(p); }
jlong NewMatrix(JNIEnv*, jclass, jlong src) {
    return reinterpret_cast<jlong>(src ? OH_Drawing_MatrixCopy(Matrix(src)) : OH_Drawing_MatrixCreate());
}
void DestroyMatrix(void* p) { OH_Drawing_MatrixDestroy(static_cast<OH_Drawing_Matrix*>(p)); }
jlong MatrixFinalizer(JNIEnv*, jclass) { return reinterpret_cast<jlong>(&DestroyMatrix); }
void SetValues(OH_Drawing_Matrix* m, const float* v) {
    OH_Drawing_MatrixSetMatrix(m, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
}
void CopyMatrix(jlong dst, jlong src) { float values[9]; OH_Drawing_MatrixGetAll(Matrix(src), values); SetValues(Matrix(dst), values); }
void MatrixReset(jlong ptr) { OH_Drawing_MatrixReset(Matrix(ptr)); }
jboolean MatrixIdentity(jlong ptr) { return OH_Drawing_MatrixIsIdentity(Matrix(ptr)); }
jboolean MatrixAffine(jlong ptr) { bool yes = false; OH_Drawing_MatrixIsAffine(Matrix(ptr), &yes); return yes; }
jboolean MatrixRectStaysRect(jlong ptr) { bool yes = false; OH_Drawing_MatrixRectStaysRect(Matrix(ptr), &yes); return yes; }
jboolean MatrixEquals(jlong a, jlong b) { return OH_Drawing_MatrixIsEqual(Matrix(a), Matrix(b)); }
void MatrixTranslate(jlong p, jfloat x, jfloat y) { MatrixReset(p); OH_Drawing_MatrixPostTranslate(Matrix(p), x, y); }
void MatrixScale(jlong p, jfloat x, jfloat y) { MatrixReset(p); OH_Drawing_MatrixPostScale(Matrix(p), x, y, 0, 0); }
void MatrixScalePivot(jlong p, jfloat x, jfloat y, jfloat px, jfloat py) { MatrixReset(p); OH_Drawing_MatrixPostScale(Matrix(p), x, y, px, py); }
void MatrixRotate(jlong p, jfloat a) { MatrixReset(p); OH_Drawing_MatrixPostRotate(Matrix(p), a, 0, 0); }
void MatrixRotatePivot(jlong p, jfloat a, jfloat x, jfloat y) { MatrixReset(p); OH_Drawing_MatrixPostRotate(Matrix(p), a, x, y); }
void MatrixPreTranslate(jlong p, jfloat x, jfloat y) { OH_Drawing_MatrixPreTranslate(Matrix(p), x, y); }
void MatrixPostTranslate(jlong p, jfloat x, jfloat y) { OH_Drawing_MatrixPostTranslate(Matrix(p), x, y); }
void MatrixPreScale(jlong p, jfloat x, jfloat y) { OH_Drawing_MatrixPreScale(Matrix(p), x, y, 0, 0); }
void MatrixPostScale(jlong p, jfloat x, jfloat y) { OH_Drawing_MatrixPostScale(Matrix(p), x, y, 0, 0); }
void MatrixPreConcat(jlong p, jlong other) { OH_Drawing_MatrixPreConcat(Matrix(p), Matrix(other)); }
void MatrixConcat(jlong p, jlong a, jlong b) { OH_Drawing_MatrixConcat(Matrix(p), Matrix(a), Matrix(b)); }
jboolean MatrixInvert(jlong p, jlong inverse) { return inverse && OH_Drawing_MatrixInvert(Matrix(p), Matrix(inverse)); }
void MatrixGetValues(JNIEnv* env, jclass, jlong p, jfloatArray output) {
    float values[9]; OH_Drawing_MatrixGetAll(Matrix(p), values); env->SetFloatArrayRegion(output, 0, 9, values);
}
void MatrixSetValues(JNIEnv* env, jclass, jlong p, jfloatArray input) {
    float values[9]; env->GetFloatArrayRegion(input, 0, 9, values); if (!env->ExceptionCheck()) SetValues(Matrix(p), values);
}
using DrawingRect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>;
DrawingRect ReadRectF(JNIEnv* env, jobject object) {
    jclass type = env->GetObjectClass(object);
    jfieldID left = env->GetFieldID(type, "left", "F"), top = env->GetFieldID(type, "top", "F");
    jfieldID right = env->GetFieldID(type, "right", "F"), bottom = env->GetFieldID(type, "bottom", "F");
    env->DeleteLocalRef(type);
    if (!left || !top || !right || !bottom) return DrawingRect(nullptr, OH_Drawing_RectDestroy);
    return DrawingRect(OH_Drawing_RectCreate(env->GetFloatField(object, left), env->GetFloatField(object, top),
                env->GetFloatField(object, right), env->GetFloatField(object, bottom)), OH_Drawing_RectDestroy);
}
jboolean MatrixRectToRect(JNIEnv* env, jclass, jlong ptr, jobject source, jobject destination, jint scale) {
    auto src = ReadRectF(env, source), dst = ReadRectF(env, destination);
    if (!src || !dst || scale < 0 || scale > 3) return false;
    return OH_Drawing_MatrixSetRectToRect(Matrix(ptr), src.get(), dst.get(), static_cast<OH_Drawing_ScaleToFit>(scale));
}
jboolean MatrixMapRect(JNIEnv* env, jclass, jlong ptr, jobject destination, jobject source) {
    auto src = ReadRectF(env, source);
    auto dst = DrawingRect(OH_Drawing_RectCreate(0,0,0,0), OH_Drawing_RectDestroy);
    if (!src || !dst) return false;
    bool rectangular = OH_Drawing_MatrixMapRect(Matrix(ptr), src.get(), dst.get());
    jclass type = env->GetObjectClass(destination);
    const char* fields[] = {"left", "top", "right", "bottom"};
    float values[] = {OH_Drawing_RectGetLeft(dst.get()), OH_Drawing_RectGetTop(dst.get()),
                      OH_Drawing_RectGetRight(dst.get()), OH_Drawing_RectGetBottom(dst.get())};
    for (int i=0;i<4;i++) { auto field = env->GetFieldID(type, fields[i], "F"); if (!field) break; env->SetFloatField(destination, field, values[i]); }
    env->DeleteLocalRef(type);
    return rectangular;
}
void NodeMatrix(jlong ptr, jlong output) {
    auto& n = Get(ptr);
    MatrixReset(output);
    OH_Drawing_MatrixPostScale(Matrix(output), n.scaleX, n.scaleY, PivotX(ptr), PivotY(ptr));
    OH_Drawing_MatrixPostRotate(Matrix(output), n.rotation, PivotX(ptr), PivotY(ptr));
    OH_Drawing_MatrixPostTranslate(Matrix(output), n.tx, n.ty);
}
void NodeInverse(jlong ptr, jlong output) {
    auto temp = std::unique_ptr<OH_Drawing_Matrix, decltype(&OH_Drawing_MatrixDestroy)>(OH_Drawing_MatrixCreate(), OH_Drawing_MatrixDestroy);
    NodeMatrix(ptr, reinterpret_cast<jlong>(temp.get()));
    OH_Drawing_MatrixInvert(temp.get(), Matrix(output));
}

OH_Drawing_Region* Region(jlong p) { return reinterpret_cast<OH_Drawing_Region*>(p); }
jlong NewRegion(JNIEnv*, jclass) { return reinterpret_cast<jlong>(OH_Drawing_RegionCreate()); }
void DeleteRegion(JNIEnv*, jclass, jlong p) { OH_Drawing_RegionDestroy(Region(p)); }
jfieldID regionPtr;
OH_Drawing_Region* ObjRegion(JNIEnv* env, jobject obj) { return Region(env->GetLongField(obj, regionPtr)); }
jboolean RegionEmpty(JNIEnv* env, jobject obj) { bool yes = false; OH_Drawing_RegionIsEmpty(ObjRegion(env, obj), &yes); return yes; }
jboolean RegionRect(JNIEnv* env, jobject obj) { bool yes = false; OH_Drawing_RegionIsRect(ObjRegion(env, obj), &yes); return yes; }
jboolean RegionComplex(JNIEnv* env, jobject obj) { bool yes = false; OH_Drawing_RegionIsComplex(ObjRegion(env, obj), &yes); return yes; }
jboolean RegionContains(JNIEnv* env, jobject obj, jint x, jint y) { return OH_Drawing_RegionContains(ObjRegion(env, obj), x, y); }
jboolean RegionSetRect(JNIEnv*, jclass, jlong dst, jint l, jint t, jint r, jint b) {
    auto rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>(OH_Drawing_RectCreate(l, t, r, b), OH_Drawing_RectDestroy);
    return OH_Drawing_RegionSetRect(Region(dst), rect.get());
}
void RegionSet(JNIEnv*, jclass, jlong dst, jlong src) {
    if (dst != src) OH_Drawing_RegionOp(Region(dst), Region(src), REGION_OP_MODE_REPLACE);
}
using DrawingRegion = std::unique_ptr<OH_Drawing_Region, decltype(&OH_Drawing_RegionDestroy)>;

jboolean ApplyRegionOp(OH_Drawing_Region* dst, OH_Drawing_Region* first,
                       const OH_Drawing_Region* second, jint op) {
    if (op < REGION_OP_MODE_DIFFERENCE || op > REGION_OP_MODE_REPLACE) return false;
    auto mode = static_cast<OH_Drawing_RegionOpMode>(op);
    if (dst == second) {
        // Keep the second operand intact until the operation is complete.
        DrawingRegion result(OH_Drawing_RegionCopy(first), OH_Drawing_RegionDestroy);
        if (!result) return false;
        OH_Drawing_RegionOp(result.get(), second, mode);
        return OH_Drawing_RegionOp(dst, result.get(), REGION_OP_MODE_REPLACE);
    }
    if (dst != first) OH_Drawing_RegionOp(dst, first, REGION_OP_MODE_REPLACE);
    return OH_Drawing_RegionOp(dst, second, mode);
}

DrawingRegion MakeRectRegion(jint l, jint t, jint r, jint b) {
    DrawingRegion region(OH_Drawing_RegionCreate(), OH_Drawing_RegionDestroy);
    if (region && l < r && t < b) {
        DrawingRect rect(OH_Drawing_RectCreate(l, t, r, b), OH_Drawing_RectDestroy);
        if (!rect) return DrawingRegion(nullptr, OH_Drawing_RegionDestroy);
        OH_Drawing_RegionSetRect(region.get(), rect.get());
    }
    return region;
}

jboolean RegionOpRect(JNIEnv*, jclass, jlong dst, jint l, jint t, jint r, jint b, jint op) {
    auto rect = MakeRectRegion(l, t, r, b);
    return rect && ApplyRegionOp(Region(dst), Region(dst), rect.get(), op);
}

jboolean RegionOpRegions(JNIEnv*, jclass, jlong dst, jlong first, jlong second, jint op) {
    return ApplyRegionOp(Region(dst), Region(first), Region(second), op);
}

jboolean RegionOpRectRegion(JNIEnv* env, jclass, jlong dst, jobject rect, jlong second, jint op) {
    if (!rect) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "rect");
        return false;
    }
    jclass type = env->GetObjectClass(rect);
    const char* names[] = {"left", "top", "right", "bottom"};
    jint value[4];
    for (int i = 0; i < 4; ++i) {
        auto field = env->GetFieldID(type, names[i], "I");
        if (!field) { env->DeleteLocalRef(type); return false; }
        value[i] = env->GetIntField(rect, field);
    }
    env->DeleteLocalRef(type);
    auto first = MakeRectRegion(value[0], value[1], value[2], value[3]);
    return first && ApplyRegionOp(Region(dst), first.get(), Region(second), op);
}

jboolean RegionBounds(JNIEnv* env, jclass, jlong ptr, jobject out) {
    auto rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>(OH_Drawing_RectCreate(0,0,0,0), OH_Drawing_RectDestroy);
    OH_Drawing_RegionGetBounds(Region(ptr), rect.get());
    jclass type = env->GetObjectClass(out);
    const char* fields[] = {"left", "top", "right", "bottom"};
    jint values[] = {jint(OH_Drawing_RectGetLeft(rect.get())), jint(OH_Drawing_RectGetTop(rect.get())),
                     jint(OH_Drawing_RectGetRight(rect.get())), jint(OH_Drawing_RectGetBottom(rect.get()))};
    for (int i=0;i<4;i++) { auto field = env->GetFieldID(type, fields[i], "I"); if (!field) break; env->SetIntField(out, field, values[i]); }
    env->DeleteLocalRef(type);
    bool empty = false; OH_Drawing_RegionIsEmpty(Region(ptr), &empty); return !empty;
}
jboolean RegionEquals(JNIEnv*, jclass, jlong a, jlong b) {
    if (a == b) return true;
    auto copy = std::unique_ptr<OH_Drawing_Region, decltype(&OH_Drawing_RegionDestroy)>(OH_Drawing_RegionCopy(Region(a)), OH_Drawing_RegionDestroy);
    if (!copy) return false;
    OH_Drawing_RegionOp(copy.get(), Region(b), REGION_OP_MODE_XOR);
    bool empty = false; OH_Drawing_RegionIsEmpty(copy.get(), &empty); return empty;
}

template<char Primitive>
jlong GetMultiSetter(JNIEnv* env, jclass, jclass target, jstring name, jint count) {
    if (count < 1 || count > 254) return 0;
    const char* utf = env->GetStringUTFChars(name, nullptr);
    if (!utf) return 0;
    std::string signature = "(" + std::string(count, Primitive) + ")V";
    jmethodID setter = env->GetMethodID(target, utf, signature.c_str());
    env->ReleaseStringUTFChars(name, utf);
    if (!setter && env->ExceptionCheck()) {
        jthrowable error = env->ExceptionOccurred();
        env->ExceptionClear();
        jclass missing = env->FindClass("java/lang/NoSuchMethodError");
        if (missing && !env->IsInstanceOf(error, missing)) env->Throw(error);
        env->DeleteLocalRef(missing);
        env->DeleteLocalRef(error);
    }
    return reinterpret_cast<jlong>(setter);
}
template<char Primitive>
jlong GetSetter(JNIEnv* env, jclass type, jclass target, jstring name) {
    return GetMultiSetter<Primitive>(env, type, target, name, 1);
}
template<typename T>
void CallSetter(JNIEnv* env, jclass, jobject target, jlong method, T value) {
    env->CallVoidMethod(target, reinterpret_cast<jmethodID>(method), value);
}
template<typename T>
void CallTwoSetter(JNIEnv* env, jclass, jobject target, jlong method, T a, T b) {
    env->CallVoidMethod(target, reinterpret_cast<jmethodID>(method), a, b);
}
template<typename T>
void CallFourSetter(JNIEnv* env, jclass, jobject target, jlong method, T a, T b, T c, T d) {
    env->CallVoidMethod(target, reinterpret_cast<jmethodID>(method), a, b, c, d);
}
void CallMultiFloatSetter(JNIEnv* env, jclass, jobject target, jlong method, jfloatArray values) {
    const jsize count = env->GetArrayLength(values);
    std::vector<jfloat> floats(count);
    env->GetFloatArrayRegion(values, 0, count, floats.data());
    if (env->ExceptionCheck()) return;
    std::vector<jvalue> args(count);
    for (jsize i = 0; i < count; ++i) args[i].f = floats[i];
    env->CallVoidMethodA(target, reinterpret_cast<jmethodID>(method), args.data());
}
void CallMultiIntSetter(JNIEnv* env, jclass, jobject target, jlong method, jintArray values) {
    const jsize count = env->GetArrayLength(values);
    std::vector<jint> ints(count);
    env->GetIntArrayRegion(values, 0, count, ints.data());
    if (env->ExceptionCheck()) return;
    std::vector<jvalue> args(count);
    for (jsize i = 0; i < count; ++i) args[i].i = ints[i];
    env->CallVoidMethodA(target, reinterpret_cast<jmethodID>(method), args.data());
}

struct InterpolatorFrame {
    jint time = 0;
    std::vector<jfloat> values;
    std::array<float, 4> blend{0, 0, 1, 1};
};
struct SoftwareInterpolator {
    jint valueCount;
    std::vector<InterpolatorFrame> frames;
    float repeat = 1;
    bool mirror = false;
};
SoftwareInterpolator& Interpolator(jlong p) { return *reinterpret_cast<SoftwareInterpolator*>(p); }
jlong CreateInterpolator(JNIEnv*, jclass, jint values, jint frames) {
    return reinterpret_cast<jlong>(new SoftwareInterpolator{values, std::vector<InterpolatorFrame>(frames)});
}
void DeleteInterpolator(JNIEnv*, jclass, jlong p) { delete &Interpolator(p); }
void ResetInterpolator(JNIEnv*, jclass, jlong p, jint values, jint frames) {
    Interpolator(p) = SoftwareInterpolator{values, std::vector<InterpolatorFrame>(frames)};
}
void SetInterpolatorFrame(JNIEnv* env, jclass, jlong p, jint index, jint time, jfloatArray values, jfloatArray blend) {
    auto& interpolator = Interpolator(p);
    auto& frame = interpolator.frames.at(index);
    frame.time = time;
    frame.values.resize(interpolator.valueCount);
    env->GetFloatArrayRegion(values, 0, interpolator.valueCount, frame.values.data());
    frame.blend = {0, 0, 1, 1};
    if (blend && !env->ExceptionCheck()) env->GetFloatArrayRegion(blend, 0, 4, frame.blend.data());
}
void SetInterpolatorRepeat(JNIEnv*, jclass, jlong p, jfloat repeat, jboolean mirror) {
    auto& interpolator = Interpolator(p);
    interpolator.repeat = repeat;
    interpolator.mirror = mirror;
}
float CubicCoordinate(float t, float a, float b) {
    const float u = 1 - t;
    return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
}
float InterpolateBlend(float fraction, const std::array<float, 4>& blend) {
    if (blend[0] == blend[1] && blend[2] == blend[3]) return fraction;
    float low = 0, high = 1;
    for (int i = 0; i < 24; ++i) {
        const float middle = (low + high) * .5f;
        if (CubicCoordinate(middle, blend[0], blend[2]) < fraction) low = middle;
        else high = middle;
    }
    return CubicCoordinate((low + high) * .5f, blend[1], blend[3]);
}
jint InterpolatorValues(JNIEnv* env, jclass, jlong p, jint time, jfloatArray output) {
    auto& interpolator = Interpolator(p);
    auto& frames = interpolator.frames;
    if (frames.empty() || frames.front().values.empty() || frames.back().values.empty()) return 1;
    const double start = frames.front().time, duration = double(frames.back().time) - start;
    double local = double(time) - start;
    jint result = 0;
    if (local < 0) { local = 0; result = 1; }
    else if (local > duration * interpolator.repeat) { local = duration * interpolator.repeat; result = 2; }
    if (duration > 0 && local > 0) {
        double cycle = std::floor(local / duration);
        local -= cycle * duration;
        if (local == 0) { local = duration; cycle -= 1; }
        if (interpolator.mirror && std::fmod(cycle, 2) != 0) local = duration - local;
    }
    const double position = start + local;
    if (!output) return result;
    auto next = std::lower_bound(frames.begin(), frames.end(), position,
        [](const InterpolatorFrame& frame, double value) { return frame.time < value; });
    if (next == frames.end()) next = frames.end() - 1;
    if (next == frames.begin() || position == next->time) {
        env->SetFloatArrayRegion(output, 0, interpolator.valueCount, next->values.data());
        return result;
    }
    const auto& previous = *(next - 1);
    if (previous.values.empty() || next->values.empty()) return result;
    float fraction = float((position - previous.time) / (double(next->time) - previous.time));
    fraction = InterpolateBlend(fraction, previous.blend);
    std::vector<jfloat> values(interpolator.valueCount);
    for (jint i = 0; i < interpolator.valueCount; ++i) {
        values[i] = previous.values[i] + fraction * (next->values[i] - previous.values[i]);
    }
    env->SetFloatArrayRegion(output, 0, interpolator.valueCount, values.data());
    return result;
}

struct PathState {
    OH_Drawing_Path* path = OH_Drawing_PathCreate();
    OH_Drawing_Point2D start{}, last{};
    int contours = 0;
    bool sampledCommands = true;
    ~PathState() { OH_Drawing_PathDestroy(path); }
};
PathState& P(jlong p) { return *reinterpret_cast<PathState*>(p); }
OH_Drawing_Path* Path(jlong p) { return P(p).path; }
jboolean OutlinePath(jlong ptr, jlong path, jfloat alpha) {
    auto& n = Get(ptr); n.outlineKind = 3; n.outlineAlpha = alpha;
    n.outlinePath = std::shared_ptr<OH_Drawing_Path>(OH_Drawing_PathCopy(Path(path)), OH_Drawing_PathDestroy);
    return true;
}
jlong NewPath(JNIEnv*, jclass) { return reinterpret_cast<jlong>(new PathState()); }
void PathSet(JNIEnv*, jclass, jlong dst, jlong src) {
    if (dst == src) return;
    auto& a = P(dst); const auto& b = P(src);
    OH_Drawing_PathSetPath(a.path, b.path);
    a.start = b.start; a.last = b.last; a.contours = b.contours; a.sampledCommands = b.sampledCommands;
}
jlong ClonePath(JNIEnv* env, jclass type, jlong p) {
    jlong clone = NewPath(env, type); PathSet(env, type, clone, p); return clone;
}
void DestroyPath(void* p) { delete static_cast<PathState*>(p); }
jlong PathFinalizer(JNIEnv*, jclass) { return reinterpret_cast<jlong>(&DestroyPath); }
void PathReset(jlong p) { OH_Drawing_PathReset(Path(p)); P(p).contours = 0; P(p).sampledCommands = true; }
jboolean PathEmpty(jlong p) { bool empty = false; OH_Drawing_PathIsEmpty(Path(p), &empty); return empty; }
jint PathFill(jlong p) { OH_Drawing_PathFillType type = PATH_FILL_TYPE_WINDING; OH_Drawing_PathGetFillType(Path(p), &type); return type; }
void PathSetFill(jlong p, jint type) { OH_Drawing_PathSetFillType(Path(p), static_cast<OH_Drawing_PathFillType>(type)); }
void PathMove(JNIEnv*, jclass, jlong p, jfloat x, jfloat y) {
    auto& state = P(p); state.contours++; state.start = state.last = {x,y};
    OH_Drawing_PathMoveTo(state.path, x, y);
}
void EndPoint(jlong p, float x, float y) {
    auto& state = P(p); if (!state.contours) { state.contours = 1; state.start = {0,0}; } state.last = {x,y};
}
void PathLine(JNIEnv*, jclass, jlong p, jfloat x, jfloat y) { OH_Drawing_PathLineTo(Path(p), x, y); EndPoint(p,x,y); }
void PathQuad(JNIEnv*, jclass, jlong p, jfloat x, jfloat y, jfloat ex, jfloat ey) { OH_Drawing_PathQuadTo(Path(p), x, y, ex, ey); EndPoint(p,ex,ey); }
void PathCubic(JNIEnv*, jclass, jlong p, jfloat x, jfloat y, jfloat x2, jfloat y2, jfloat ex, jfloat ey) { OH_Drawing_PathCubicTo(Path(p), x, y, x2, y2, ex, ey); EndPoint(p,ex,ey); }
void PathArcTo(JNIEnv* env, jclass type, jlong p, jfloat l, jfloat t, jfloat r, jfloat b,
               jfloat start, jfloat sweep, jboolean forceMove) {
    if (l > r || t > b || !std::isfinite(start) || !std::isfinite(sweep)) return;
    auto point = [&](float degrees) {
        const double angle = degrees * (3.141592653589793 / 180.0);
        return OH_Drawing_Point2D{l + (r-l) * float(0.5 + 0.5 * std::cos(angle)),
                                  t + (b-t) * float(0.5 + 0.5 * std::sin(angle))};
    };
    start = std::fmod(start, 360.f);
    sweep = std::fmod(sweep, 360.f);
    const auto first = point(start);
    // PathArcTo connects to the active contour. An empty path starts at the arc.
    if (forceMove || PathEmpty(p)) PathMove(env, type, p, first.x, first.y);
    else if (!sweep) PathLine(env, type, p, first.x, first.y);
    if (!sweep) return;
    OH_Drawing_PathArcTo(Path(p), l, t, r, b, start, sweep);
    const auto last = point(start + sweep);
    EndPoint(p, last.x, last.y);
}
void PathClose(JNIEnv*, jclass, jlong p) { OH_Drawing_PathClose(Path(p)); P(p).last = P(p).start; }
void PathRect(JNIEnv*, jclass, jlong p, jfloat l, jfloat t, jfloat r, jfloat b, jint dir) {
    OH_Drawing_PathAddRect(Path(p), l, t, r, b, static_cast<OH_Drawing_PathDirection>(dir));
    P(p).sampledCommands = false;
}
void PathRoundRect(JNIEnv*, jclass, jlong p, jfloat l, jfloat t, jfloat r, jfloat b, jfloat rx, jfloat ry, jint dir) {
    auto rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>(OH_Drawing_RectCreate(l,t,r,b), OH_Drawing_RectDestroy);
    auto rounded = std::unique_ptr<OH_Drawing_RoundRect, decltype(&OH_Drawing_RoundRectDestroy)>(OH_Drawing_RoundRectCreate(rect.get(), rx, ry), OH_Drawing_RoundRectDestroy);
    OH_Drawing_PathAddRoundRect(Path(p), rounded.get(), static_cast<OH_Drawing_PathDirection>(dir));
    P(p).sampledCommands = false;
}
void PathRoundRectRadii(JNIEnv* env, jclass, jlong p, jfloat l, jfloat t, jfloat r, jfloat b,
                        jfloatArray radii, jint dir) {
    // Android 11 GradientDrawable uses the array overload, even for a single rounded edge.
    if (!radii || env->GetArrayLength(radii) < 8) {
        env->ThrowNew(env->FindClass("java/lang/ArrayIndexOutOfBoundsException"), "Eight corner radii required");
        return;
    }
    jfloat values[8];
    env->GetFloatArrayRegion(radii, 0, 8, values);
    if (env->ExceptionCheck()) return;
    auto rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>(
        OH_Drawing_RectCreate(l, t, r, b), OH_Drawing_RectDestroy);
    if (!rect) return;
    auto rounded = std::unique_ptr<OH_Drawing_RoundRect, decltype(&OH_Drawing_RoundRectDestroy)>(
        OH_Drawing_RoundRectCreate(rect.get(), 0, 0), OH_Drawing_RoundRectDestroy);
    if (!rounded) return;
    constexpr OH_Drawing_CornerPos corners[] = {
        CORNER_POS_TOP_LEFT, CORNER_POS_TOP_RIGHT, CORNER_POS_BOTTOM_RIGHT, CORNER_POS_BOTTOM_LEFT
    };
    for (int i = 0; i < 4; ++i) {
        float x = values[2*i], y = values[2*i+1];
        if (!std::isfinite(x) || !std::isfinite(y)) return;
        if (x <= 0 || y <= 0) x = y = 0;
        OH_Drawing_RoundRectSetCorner(rounded.get(), corners[i], {x, y});
    }
    OH_Drawing_PathAddRoundRect(Path(p), rounded.get(), static_cast<OH_Drawing_PathDirection>(dir));
    P(p).sampledCommands = false;
}
jfloatArray PathApproximate(JNIEnv* env, jclass, jlong p, jfloat error) {
    // The startup interpolators are single contours. Sample the actual drawing path by arc length.
    const float length = OH_Drawing_PathGetLength(Path(p), false);
    if (!(length > 0) || !(error > 0) || !std::isfinite(length) || length / error > 65536 ||
            P(p).contours != 1 || !P(p).sampledCommands) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) env->ThrowNew(ex, "Unsupported path approximation length/error");
        return nullptr;
    }
    const int steps = std::max(1, static_cast<int>(std::ceil(length / error)));
    std::vector<jfloat> points;
    points.reserve(3u * (steps + 1));
    for (int i = 0; i <= steps; ++i) {
        const float fraction = float(i) / steps;
        OH_Drawing_Point2D position{}, tangent{};
        // Preserve the exact endpoints supplied to Path.moveTo/lineTo/quadTo/cubicTo.
        // The native distance sampler rounds its computed curve length.
        if (i == 0) position = P(p).start;
        else if (i == steps) position = P(p).last;
        else if (!OH_Drawing_PathGetPositionTangent(Path(p), false, fraction * length, &position, &tangent)) {
            jclass ex = env->FindClass("java/lang/IllegalArgumentException");
            if (ex) env->ThrowNew(ex, "Path sampling failed");
            return nullptr;
        }
        points.insert(points.end(), {fraction, position.x, position.y});
    }
    auto result = env->NewFloatArray(points.size());
    if (result) env->SetFloatArrayRegion(result, 0, points.size(), points.data());
    return result;
}

#define METHOD(name, signature, ...) {name, signature, reinterpret_cast<void*>(__VA_ARGS__)}
#define PROP(Setter, Getter, NativeType, Signature, Field) \
    METHOD(Setter, "(J" Signature ")Z", Set<NativeType, &Node::Field>), \
    METHOD(Getter, "(J)" Signature, Read<NativeType, &Node::Field>)
}

// Borrowed for the duration of the calling Canvas operation.
OH_Drawing_Path* GetGuestPathForDrawing(jlong handle) { return Path(handle); }

bool RegisterGuestRenderNode(JNIEnv* env) {
    jclass type = env->FindClass("android/graphics/RenderNode");
    if (!type) return false;
    const JNINativeMethod methods[] = {
        METHOD("nCreate", "(Ljava/lang/String;)J", Create),
        METHOD("nGetNativeFinalizer", "()J", Finalizer),
        METHOD("nIsValid", "(J)Z", Valid), METHOD("nSetDisplayList", "(JJ)V", SetDisplayList), METHOD("nGetUniqueId", "(J)J", UniqueId),
        METHOD("nRequestPositionUpdates", "(JLandroid/graphics/RenderNode$PositionUpdateListener;)V", RequestPositionUpdates),
        METHOD("nHasIdentityMatrix", "(J)Z", Identity),
        METHOD("nSetOutlineNone", "(J)Z", OutlineNone), METHOD("nSetOutlineEmpty", "(J)Z", OutlineEmpty),
        METHOD("nSetOutlineRoundRect", "(JIIIIFF)Z", OutlineRoundRect), METHOD("nSetOutlinePath", "(JJF)Z", OutlinePath),
        METHOD("nHasShadow", "(J)Z", HasShadow),
        METHOD("nGetTransformMatrix", "(JJ)V", NodeMatrix), METHOD("nGetInverseTransformMatrix", "(JJ)V", NodeInverse),
        METHOD("nSetLeftTopRightBottom", "(JIIII)Z", Bounds),
        METHOD("nGetWidth", "(J)I", Width), METHOD("nGetHeight", "(J)I", Height),
        METHOD("nOffsetLeftAndRight", "(JI)Z", OffsetX), METHOD("nOffsetTopAndBottom", "(JI)Z", OffsetY),
        PROP("nSetLeft", "nGetLeft", jint, "I", left), PROP("nSetTop", "nGetTop", jint, "I", top),
        PROP("nSetRight", "nGetRight", jint, "I", right), PROP("nSetBottom", "nGetBottom", jint, "I", bottom),
        PROP("nSetAlpha", "nGetAlpha", jfloat, "F", alpha),
        PROP("nSetScaleX", "nGetScaleX", jfloat, "F", scaleX), PROP("nSetScaleY", "nGetScaleY", jfloat, "F", scaleY),
        PROP("nSetTranslationX", "nGetTranslationX", jfloat, "F", tx), PROP("nSetTranslationY", "nGetTranslationY", jfloat, "F", ty),
        PROP("nSetTranslationZ", "nGetTranslationZ", jfloat, "F", tz),
        PROP("nSetRotation", "nGetRotation", jfloat, "F", rotation), PROP("nSetRotationX", "nGetRotationX", jfloat, "F", rotationX),
        PROP("nSetRotationY", "nGetRotationY", jfloat, "F", rotationY), PROP("nSetElevation", "nGetElevation", jfloat, "F", elevation),
        PROP("nSetCameraDistance", "nGetCameraDistance", jfloat, "F", cameraDistance),
        PROP("nSetClipToBounds", "nGetClipToBounds", jboolean, "Z", clipToBounds),
        PROP("nSetClipToOutline", "nGetClipToOutline", jboolean, "Z", clipToOutline),
        PROP("nSetHasOverlappingRendering", "nHasOverlappingRendering", jboolean, "Z", overlapping),
        PROP("nSetAllowForceDark", "nGetAllowForceDark", jboolean, "Z", forceDark),
        METHOD("nSetLayerPaint", "(JJ)Z", SetLayerPaint),
        PROP("nSetLayerType", "nGetLayerType", jint, "I", layerType),
        PROP("nSetAmbientShadowColor", "nGetAmbientShadowColor", jint, "I", ambientShadow),
        PROP("nSetSpotShadowColor", "nGetSpotShadowColor", jint, "I", spotShadow),
        METHOD("nSetProjectBackwards", "(JZ)Z", Set<jboolean, &Node::projectBackwards>),
        METHOD("nSetProjectionReceiver", "(JZ)Z", Set<jboolean, &Node::projectionReceiver>),
        METHOD("nSetPivotX", "(JF)Z", SetPivotX), METHOD("nSetPivotY", "(JF)Z", SetPivotY),
        METHOD("nGetPivotX", "(J)F", PivotX), METHOD("nGetPivotY", "(J)F", PivotY),
        METHOD("nResetPivot", "(J)Z", ResetPivot), METHOD("nIsPivotExplicitlySet", "(J)Z", Read<jboolean, &Node::explicitPivot>),
    };
    bool ok = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    if (!ok) return false;
    const JNINativeMethod matrixMethods[] = {
        METHOD("nCreate", "(J)J", NewMatrix), METHOD("nGetNativeFinalizer", "()J", MatrixFinalizer),
        METHOD("nReset", "(J)V", MatrixReset), METHOD("nSet", "(JJ)V", CopyMatrix),
        METHOD("nIsIdentity", "(J)Z", MatrixIdentity), METHOD("nIsAffine", "(J)Z", MatrixAffine),
        METHOD("nRectStaysRect", "(J)Z", MatrixRectStaysRect), METHOD("nEquals", "(JJ)Z", MatrixEquals),
        METHOD("nSetTranslate", "(JFF)V", MatrixTranslate), METHOD("nSetScale", "(JFF)V", MatrixScale),
        METHOD("nSetScale", "(JFFFF)V", MatrixScalePivot),
        METHOD("nSetRotate", "(JF)V", MatrixRotate), METHOD("nSetRotate", "(JFFF)V", MatrixRotatePivot),
        METHOD("nPreTranslate", "(JFF)V", MatrixPreTranslate), METHOD("nPostTranslate", "(JFF)V", MatrixPostTranslate),
        METHOD("nPreScale", "(JFF)V", MatrixPreScale), METHOD("nPostScale", "(JFF)V", MatrixPostScale),
        METHOD("nPreConcat", "(JJ)V", MatrixPreConcat), METHOD("nSetConcat", "(JJJ)V", MatrixConcat),
        METHOD("nInvert", "(JJ)Z", MatrixInvert),
        METHOD("nGetValues", "(J[F)V", MatrixGetValues), METHOD("nSetValues", "(J[F)V", MatrixSetValues),
        METHOD("nSetRectToRect", "(JLandroid/graphics/RectF;Landroid/graphics/RectF;I)Z", MatrixRectToRect),
        METHOD("nMapRect", "(JLandroid/graphics/RectF;Landroid/graphics/RectF;)Z", MatrixMapRect),
    };
    type = env->FindClass("android/graphics/Matrix");
    if (!type) return false;
    ok = env->RegisterNatives(type, matrixMethods, sizeof(matrixMethods) / sizeof(matrixMethods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    if (!ok) return false;
    const JNINativeMethod regionMethods[] = {
        METHOD("nativeConstructor", "()J", NewRegion), METHOD("nativeDestructor", "(J)V", DeleteRegion),
        METHOD("nativeSetRect", "(JIIII)Z", RegionSetRect), METHOD("nativeSetRegion", "(JJ)V", RegionSet),
        METHOD("nativeOp", "(JIIIII)Z", RegionOpRect), METHOD("nativeOp", "(JJJI)Z", RegionOpRegions),
        METHOD("nativeOp", "(JLandroid/graphics/Rect;JI)Z", RegionOpRectRegion),
        METHOD("nativeGetBounds", "(JLandroid/graphics/Rect;)Z", RegionBounds), METHOD("nativeEquals", "(JJ)Z", RegionEquals),
        METHOD("isEmpty", "()Z", RegionEmpty), METHOD("isRect", "()Z", RegionRect), METHOD("isComplex", "()Z", RegionComplex),
        METHOD("contains", "(II)Z", RegionContains),
    };
    type = env->FindClass("android/graphics/Region");
    if (!type) return false;
    regionPtr = env->GetFieldID(type, "mNativeRegion", "J");
    ok = regionPtr && env->RegisterNatives(type, regionMethods, sizeof(regionMethods) / sizeof(regionMethods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    if (!ok) return false;
    const JNINativeMethod pathMethods[] = {
        METHOD("nInit", "()J", NewPath), METHOD("nInit", "(J)J", ClonePath), METHOD("nGetFinalizer", "()J", PathFinalizer),
        METHOD("nSet", "(JJ)V", PathSet), METHOD("nReset", "(J)V", PathReset), METHOD("nRewind", "(J)V", PathReset),
        METHOD("nIsEmpty", "(J)Z", PathEmpty), METHOD("nGetFillType", "(J)I", PathFill), METHOD("nSetFillType", "(JI)V", PathSetFill),
        METHOD("nArcTo", "(JFFFFFFZ)V", PathArcTo),
        METHOD("nMoveTo", "(JFF)V", PathMove), METHOD("nLineTo", "(JFF)V", PathLine),
        METHOD("nQuadTo", "(JFFFF)V", PathQuad), METHOD("nCubicTo", "(JFFFFFF)V", PathCubic), METHOD("nClose", "(J)V", PathClose),
        METHOD("nAddRect", "(JFFFFI)V", PathRect), METHOD("nAddRoundRect", "(JFFFFFFI)V", PathRoundRect),
        METHOD("nAddRoundRect", "(JFFFF[FI)V", PathRoundRectRadii),
        METHOD("nApproximate", "(JF)[F", PathApproximate),
    };
    type = env->FindClass("android/graphics/Path");
    if (!type) return false;
    ok = env->RegisterNatives(type, pathMethods, sizeof(pathMethods) / sizeof(pathMethods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    if (!ok) return false;
    const JNINativeMethod animationMethods[] = {
        METHOD("nGetFloatMethod", "(Ljava/lang/Class;Ljava/lang/String;)J", GetSetter<'F'>),
        METHOD("nGetIntMethod", "(Ljava/lang/Class;Ljava/lang/String;)J", GetSetter<'I'>),
        METHOD("nGetMultipleFloatMethod", "(Ljava/lang/Class;Ljava/lang/String;I)J", GetMultiSetter<'F'>),
        METHOD("nGetMultipleIntMethod", "(Ljava/lang/Class;Ljava/lang/String;I)J", GetMultiSetter<'I'>),
        METHOD("nCallFloatMethod", "(Ljava/lang/Object;JF)V", CallSetter<jfloat>),
        METHOD("nCallIntMethod", "(Ljava/lang/Object;JI)V", CallSetter<jint>),
        METHOD("nCallTwoFloatMethod", "(Ljava/lang/Object;JFF)V", CallTwoSetter<jfloat>),
        METHOD("nCallTwoIntMethod", "(Ljava/lang/Object;JII)V", CallTwoSetter<jint>),
        METHOD("nCallFourFloatMethod", "(Ljava/lang/Object;JFFFF)V", CallFourSetter<jfloat>),
        METHOD("nCallFourIntMethod", "(Ljava/lang/Object;JIIII)V", CallFourSetter<jint>),
        METHOD("nCallMultipleFloatMethod", "(Ljava/lang/Object;J[F)V", CallMultiFloatSetter),
        METHOD("nCallMultipleIntMethod", "(Ljava/lang/Object;J[I)V", CallMultiIntSetter),
    };
    type = env->FindClass("android/animation/PropertyValuesHolder");
    if (!type) return false;
    ok = env->RegisterNatives(type, animationMethods, sizeof(animationMethods) / sizeof(animationMethods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    if (!ok) return false;
    const JNINativeMethod interpolationMethods[] = {
        METHOD("nativeConstructor", "(II)J", CreateInterpolator),
        METHOD("nativeDestructor", "(J)V", DeleteInterpolator),
        METHOD("nativeReset", "(JII)V", ResetInterpolator),
        METHOD("nativeSetKeyFrame", "(JII[F[F)V", SetInterpolatorFrame),
        METHOD("nativeSetRepeatMirror", "(JFZ)V", SetInterpolatorRepeat),
        METHOD("nativeTimeToValues", "(JI[F)I", InterpolatorValues),
    };
    type = env->FindClass("android/graphics/Interpolator");
    if (!type) return false;
    ok = env->RegisterNatives(type, interpolationMethods, sizeof(interpolationMethods) / sizeof(interpolationMethods[0])) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}
