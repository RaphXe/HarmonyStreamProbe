#include "jni.h"
#include <hilog/log.h>
#include "framework_bitmap.h"
#include "framework_graphics.h"
#include "guest_window.h"
#include <native_buffer/native_buffer.h>
#include <poll.h>
#include <dlfcn.h>

#include <native_drawing/drawing_bitmap.h>
#include <native_drawing/drawing_brush.h>
#include <native_drawing/drawing_canvas.h>
#include <native_drawing/drawing_color_filter.h>
#include <native_drawing/drawing_filter.h>
#include <native_drawing/drawing_image.h>
#include <native_drawing/drawing_path.h>
#include <native_drawing/drawing_pen.h>
#include <native_drawing/drawing_rect.h>
#include <native_drawing/drawing_round_rect.h>
#include <native_drawing/drawing_sampling_options.h>
#include <native_drawing/drawing_shader_effect.h>
#include <native_drawing/drawing_shadow_layer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

template <typename T>
T* Pointer(jlong ptr)
{
    return reinterpret_cast<T*>(static_cast<uintptr_t>(ptr));
}

template <typename T>
jlong Address(T* ptr)
{
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(ptr));
}

void Throw(JNIEnv* env, const char* type, const char* description)
{
    if (jclass error = env->FindClass(type)) {
        env->ThrowNew(error, description);
        env->DeleteLocalRef(error);
    }
}

using Path = std::unique_ptr<OH_Drawing_Path, decltype(&OH_Drawing_PathDestroy)>;
using Brush = std::unique_ptr<OH_Drawing_Brush, decltype(&OH_Drawing_BrushDestroy)>;
using Pen = std::unique_ptr<OH_Drawing_Pen, decltype(&OH_Drawing_PenDestroy)>;

Path NewPath()
{
    return Path(OH_Drawing_PathCreate(), OH_Drawing_PathDestroy);
}

Path ParsePath(JNIEnv* env, jstring commands)
{
    Path path = NewPath();
    if (!commands || !path) {
        Throw(env, "java/lang/IllegalArgumentException", "Vector path is unavailable");
        return Path(nullptr, OH_Drawing_PathDestroy);
    }
    const char* svg = env->GetStringUTFChars(commands, nullptr);
    if (!svg) return Path(nullptr, OH_Drawing_PathDestroy);
    const bool valid = !*svg || OH_Drawing_PathBuildFromSvgString(path.get(), svg);
    env->ReleaseStringUTFChars(commands, svg);
    if (!valid) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid Android vector path");
        return Path(nullptr, OH_Drawing_PathDestroy);
    }
    return path;
}

// Layout consumed by VectorDrawable.VFullPath through a native-order ByteBuffer.
struct PathProperties {
    float strokeWidth = 0;
    uint32_t strokeColor = 0;
    float strokeAlpha = 1;
    uint32_t fillColor = 0;
    float fillAlpha = 1;
    float trimStart = 0;
    float trimEnd = 1;
    float trimOffset = 0;
    int32_t lineCap = 0;
    int32_t lineJoin = 0;
    float miterLimit = 4;
    int32_t fillType = 0;
};
static_assert(sizeof(PathProperties) == 48);

struct GroupProperties {
    float rotation = 0;
    float pivotX = 0;
    float pivotY = 0;
    float scaleX = 1;
    float scaleY = 1;
    float translationX = 0;
    float translationY = 0;
};

uint8_t AlphaByte(float alpha)
{
    return static_cast<uint8_t>(std::lround(std::clamp(alpha, 0.f, 1.f) * 255.f));
}

uint32_t WithAlpha(uint32_t color, float opacity)
{
    const unsigned a = static_cast<unsigned>(std::lround((color >> 24) * std::clamp(opacity, 0.f, 1.f)));
    return (color & 0x00ffffffu) | (a << 24);
}

struct Node {
    virtual ~Node() = default;
    virtual void Draw(OH_Drawing_Canvas*, bool) const = 0;
    std::string name;
};

struct Group : Node {
    Group() = default;
    // Java clones and adds each child separately when copying a VectorDrawableState.
    Group(const Group& source) : Node(source), properties(source.properties) {}

    void Draw(OH_Drawing_Canvas* canvas, bool aa) const override
    {
        const auto& p = properties;
        OH_Drawing_CanvasSave(canvas);
        OH_Drawing_CanvasTranslate(canvas, p.translationX + p.pivotX, p.translationY + p.pivotY);
        OH_Drawing_CanvasRotate(canvas, p.rotation, 0, 0);
        OH_Drawing_CanvasScale(canvas, p.scaleX, p.scaleY);
        OH_Drawing_CanvasTranslate(canvas, -p.pivotX, -p.pivotY);
        for (const auto& child : children) child->Draw(canvas, aa);
        OH_Drawing_CanvasRestore(canvas);
    }

    GroupProperties properties;
    std::vector<std::unique_ptr<Node>> children;
};

struct PathNode : Node {
    explicit PathNode(bool clip) : clipping(clip) {}
    PathNode(const PathNode& source)
        : Node(source), properties(source.properties),
          outline(source.outline ? OH_Drawing_PathCopy(source.outline.get()) : nullptr, OH_Drawing_PathDestroy),
          clipping(source.clipping) {}

    void Draw(OH_Drawing_Canvas* canvas, bool aa) const override
    {
        if (!outline) return;
        if (clipping) {
            OH_Drawing_CanvasClipPath(canvas, outline.get(), INTERSECT, aa);
            return;
        }
        const auto& p = properties;
        OH_Drawing_PathSetFillType(outline.get(), p.fillType == 1 ? PATH_FILL_TYPE_EVEN_ODD : PATH_FILL_TYPE_WINDING);
        auto trimmed = TrimmedOutline();
        auto* path = trimmed ? trimmed.get() : outline.get();
        const uint32_t fill = WithAlpha(p.fillColor, p.fillAlpha);
        if (fill >> 24) {
            Brush brush(OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
            OH_Drawing_BrushSetColor(brush.get(), fill);
            OH_Drawing_BrushSetAntiAlias(brush.get(), aa);
            OH_Drawing_CanvasAttachBrush(canvas, brush.get());
            OH_Drawing_CanvasDrawPath(canvas, path);
            OH_Drawing_CanvasDetachBrush(canvas);
        }
        const uint32_t stroke = WithAlpha(p.strokeColor, p.strokeAlpha);
        if (p.strokeWidth > 0 && (stroke >> 24)) {
            Pen pen(OH_Drawing_PenCreate(), OH_Drawing_PenDestroy);
            OH_Drawing_PenSetColor(pen.get(), stroke);
            OH_Drawing_PenSetWidth(pen.get(), p.strokeWidth);
            OH_Drawing_PenSetMiterLimit(pen.get(), p.miterLimit);
            OH_Drawing_PenSetCap(pen.get(), static_cast<OH_Drawing_PenLineCapStyle>(p.lineCap));
            OH_Drawing_PenSetJoin(pen.get(), static_cast<OH_Drawing_PenLineJoinStyle>(p.lineJoin));
            OH_Drawing_PenSetAntiAlias(pen.get(), aa);
            OH_Drawing_CanvasAttachPen(canvas, pen.get());
            OH_Drawing_CanvasDrawPath(canvas, path);
            OH_Drawing_CanvasDetachPen(canvas);
        }
    }

    Path TrimmedOutline() const
    {
        if (properties.trimStart == 0 && properties.trimEnd == 1) return Path(nullptr, OH_Drawing_PathDestroy);
        auto output = NewPath();
        const float length = OH_Drawing_PathGetLength(outline.get(), false);
        auto wrap = [length](float fraction) {
            return (fraction - std::floor(fraction)) * length;
        };
        const float start = wrap(properties.trimStart + properties.trimOffset);
        const float end = wrap(properties.trimEnd + properties.trimOffset);
        auto copySegment = [&](float from, float to) {
            if (from >= to) return;
            bool extracted = false;
            OH_Drawing_PathGetSegment(outline.get(), false, from, to, true, output.get(), &extracted);
        };
        if (start > end) {
            copySegment(start, length);
            copySegment(0, end);
        } else {
            copySegment(start, end);
        }
        OH_Drawing_PathSetFillType(output.get(), properties.fillType == 1 ? PATH_FILL_TYPE_EVEN_ODD : PATH_FILL_TYPE_WINDING);
        return output;
    }

    PathProperties properties;
    Path outline{nullptr, OH_Drawing_PathDestroy};
    bool clipping;
};

struct VectorTree {
    std::unique_ptr<Group> root;
    float width = 0;
    float height = 0;
    float alpha = 1;
    bool antialias = true;
    unsigned references = 0;
};

std::mutex treeMutex;
std::unordered_map<jlong, std::unique_ptr<VectorTree>> trees;

jlong MakeTree(Group* root, const VectorTree* source)
{
    auto tree = std::make_unique<VectorTree>();
    tree->root.reset(root);
    if (source) {
        tree->width = source->width;
        tree->height = source->height;
        tree->alpha = source->alpha;
        tree->antialias = source->antialias;
    }
    std::lock_guard<std::mutex> lock(treeMutex);
    const jlong address = Address(tree.get());
    trees.emplace(address, std::move(tree));
    return address;
}

void IncTree(JNIEnv* env, jclass, jlong address)
{
    std::lock_guard<std::mutex> lock(treeMutex);
    auto found = trees.find(address);
    if (found == trees.end()) {
        Throw(env, "java/lang/UnsupportedOperationException", "Unknown guest graphics reference type");
        return;
    }
    ++found->second->references;
}

void DecTree(JNIEnv* env, jclass, jlong address)
{
    std::lock_guard<std::mutex> lock(treeMutex);
    auto found = trees.find(address);
    if (found == trees.end() || found->second->references == 0) {
        Throw(env, "java/lang/IllegalStateException", "Guest vector tree has no strong reference");
        return;
    }
    if (--found->second->references == 0) trees.erase(found);
}

jlong NewGroup(JNIEnv*, jclass) { return Address(new Group()); }
jlong CopyGroup(JNIEnv*, jclass, jlong ptr) { return Address(new Group(*Pointer<Group>(ptr))); }
jlong NewFullPath(JNIEnv*, jclass) { return Address(new PathNode(false)); }
jlong NewClipPath(JNIEnv*, jclass) { return Address(new PathNode(true)); }
jlong CopyPathNode(JNIEnv*, jclass, jlong ptr) { return Address(new PathNode(*Pointer<PathNode>(ptr))); }
jlong NewTree(JNIEnv*, jclass, jlong root) { return MakeTree(Pointer<Group>(root), nullptr); }
jlong CopyTree(JNIEnv*, jclass, jlong tree, jlong root)
{
    return MakeTree(Pointer<Group>(root), Pointer<VectorTree>(tree));
}

void AddChild(JNIEnv*, jclass, jlong parent, jlong child)
{
    Pointer<Group>(parent)->children.emplace_back(Pointer<Node>(child));
}

void SetName(JNIEnv* env, jclass, jlong node, jstring name)
{
    const char* chars = env->GetStringUTFChars(name, nullptr);
    if (!chars) return;
    Pointer<Node>(node)->name = chars;
    env->ReleaseStringUTFChars(name, chars);
}

void SetGroup(JNIEnv*, jclass, jlong group, jfloat rotation, jfloat px, jfloat py,
              jfloat sx, jfloat sy, jfloat tx, jfloat ty)
{
    Pointer<Group>(group)->properties = {rotation, px, py, sx, sy, tx, ty};
}

jboolean GetGroup(JNIEnv* env, jclass, jlong group, jfloatArray out, jint count)
{
    const auto& p = Pointer<Group>(group)->properties;
    const jfloat values[] = {p.rotation, p.pivotX, p.pivotY, p.scaleX, p.scaleY, p.translationX, p.translationY};
    if (count != 7 || env->GetArrayLength(out) < count) return JNI_FALSE;
    env->SetFloatArrayRegion(out, 0, count, values);
    return JNI_TRUE;
}

void SetShape(JNIEnv*, jclass, jlong path, jfloat strokeWidth, jint strokeColor, jfloat strokeAlpha,
              jint fillColor, jfloat fillAlpha, jfloat trimStart, jfloat trimEnd, jfloat trimOffset,
              jfloat miterLimit, jint lineCap, jint lineJoin, jint fillType)
{
    Pointer<PathNode>(path)->properties = {strokeWidth, static_cast<uint32_t>(strokeColor),
        strokeAlpha, static_cast<uint32_t>(fillColor), fillAlpha, trimStart, trimEnd, trimOffset,
        lineCap, lineJoin, miterLimit, fillType};
}

jboolean GetShape(JNIEnv* env, jclass, jlong path, jbyteArray out, jint size)
{
    if (size != static_cast<jint>(sizeof(PathProperties)) || env->GetArrayLength(out) < size) return JNI_FALSE;
    const auto& properties = Pointer<PathNode>(path)->properties;
    env->SetByteArrayRegion(out, 0, size, reinterpret_cast<const jbyte*>(&properties));
    return JNI_TRUE;
}

void UpdateGradient(JNIEnv* env, jclass, jlong, jlong shader)
{
    // Android calls both setters for solid paths, passing null to clear any gradient.
    if (shader) {
        Throw(env, "java/lang/UnsupportedOperationException", "Guest vector gradients need a shader provider");
    }
}

jint GetFillColor(JNIEnv*, jclass, jlong path) { return Pointer<PathNode>(path)->properties.fillColor; }
jint GetStrokeColor(JNIEnv*, jclass, jlong path) { return Pointer<PathNode>(path)->properties.strokeColor; }
void SetFillColor(JNIEnv*, jclass, jlong path, jint color) { Pointer<PathNode>(path)->properties.fillColor = color; }
void SetStrokeColor(JNIEnv*, jclass, jlong path, jint color) { Pointer<PathNode>(path)->properties.strokeColor = color; }

void SetPathString(JNIEnv* env, jclass, jlong node, jstring commands, jint)
{
    auto path = ParsePath(env, commands);
    if (path) Pointer<PathNode>(node)->outline = std::move(path);
}

void SetViewport(JNIEnv*, jclass, jlong tree, jfloat width, jfloat height)
{
    auto* vector = Pointer<VectorTree>(tree);
    vector->width = width;
    vector->height = height;
}

jfloat GetAlpha(JNIEnv*, jclass, jlong tree) { return Pointer<VectorTree>(tree)->alpha; }
jboolean SetAlpha(JNIEnv*, jclass, jlong tree, jfloat alpha)
{
    auto& oldAlpha = Pointer<VectorTree>(tree)->alpha;
    return std::exchange(oldAlpha, alpha) != alpha;
}
void SetAntialias(JNIEnv*, jclass, jlong tree, jboolean aa) { Pointer<VectorTree>(tree)->antialias = aa; }

struct PaintFlagFilter {
    jint clearMask = 0;
    jint setMask = 0;

    jint apply(jint flags) const { return (flags & ~clearMask) | setMask; }
};

jlong CreateFlagFilter(JNIEnv*, jclass, jint clearMask, jint setMask)
{
    return Address(new PaintFlagFilter{clearMask, setMask});
}

void DeleteFlagFilter(JNIEnv*, jclass, jlong handle)
{
    delete Pointer<PaintFlagFilter>(handle);
}

struct RasterCanvas {
    PaintFlagFilter drawFilter;
    std::shared_ptr<OH_Drawing_Bitmap> bitmap{OH_Drawing_BitmapCreate(), OH_Drawing_BitmapDestroy};
    std::unique_ptr<OH_Drawing_Canvas, decltype(&OH_Drawing_CanvasDestroy)> canvas{
        OH_Drawing_CanvasCreate(), OH_Drawing_CanvasDestroy};
};

std::mutex canvasMutex;
std::unordered_map<jlong, std::shared_ptr<RasterCanvas>> canvases;

void DeleteCanvas(void* ptr)
{
    std::lock_guard<std::mutex> lock(canvasMutex);
    canvases.erase(Address(ptr));
}

std::shared_ptr<RasterCanvas> FindCanvas(JNIEnv* env, jlong address)
{
    std::lock_guard<std::mutex> lock(canvasMutex);
    auto found = canvases.find(address);
    if (found != canvases.end()) return found->second;
    Throw(env, "java/lang/UnsupportedOperationException", "Canvas has no guest software drawing target");
    return nullptr;
}

jlong CanvasFinalizer(JNIEnv*, jclass) { return Address(&DeleteCanvas); }
void DiscardAuditCanvas(JNIEnv*, jclass, jlong handle) { DeleteCanvas(Pointer<void>(handle)); }
void CanvasCompatibility(JNIEnv* env, jclass, jint targetSdk) {
    if (targetSdk < 26) Throw(env, "java/lang/UnsupportedOperationException", "Legacy Canvas compatibility mode is unavailable");
}

jlong InitRaster(JNIEnv* env, jclass, jlong bitmap)
{
    auto target = std::make_shared<RasterCanvas>();
    if (!target->bitmap || !target->canvas) {
        Throw(env, "java/lang/OutOfMemoryError", "Cannot allocate software Canvas");
        return 0;
    }
    if (bitmap) {
        auto* source = GetGuestBitmapForDrawing(env, bitmap);
        if (!source) return 0;
        OH_Drawing_CanvasBind(target->canvas.get(), source);
    }
    const auto handle = Address(target.get());
    std::lock_guard<std::mutex> lock(canvasMutex);
    canvases.emplace(handle, std::move(target));
    return handle;
}

void SetCanvasBitmap(JNIEnv* env,jclass,jlong canvas,jlong bitmap) {
    auto target=FindCanvas(env,canvas);if(!target)return;
    if (!bitmap) { target->canvas.reset(OH_Drawing_CanvasCreate()); return; }
    auto* source=GetGuestBitmapForDrawing(env,bitmap);
    if(source)OH_Drawing_CanvasBind(target->canvas.get(),source);
}

// All primitive Canvas methods below use ART's CriticalNative calling convention.
OH_Drawing_Canvas* CanvasTarget(jlong handle) { return Pointer<RasterCanvas>(handle)->canvas.get(); }
void SetCanvasDrawFilter(jlong handle, jlong filter)
{
    // A Canvas can outlive the Java filter. Keep its masks by value.
    Pointer<RasterCanvas>(handle)->drawFilter = filter ? *Pointer<PaintFlagFilter>(filter) : PaintFlagFilter{};
}
jint CanvasWidth(jlong handle) { return OH_Drawing_CanvasGetWidth(CanvasTarget(handle)); }
jint CanvasHeight(jlong handle) { return OH_Drawing_CanvasGetHeight(CanvasTarget(handle)); }
jboolean CanvasOpaque(jlong) { return false; }
jint CanvasSaveCount(jlong handle) { return OH_Drawing_CanvasGetSaveCount(CanvasTarget(handle)); }
jint CanvasSave(jlong handle, jint) { jint count = CanvasSaveCount(handle); OH_Drawing_CanvasSave(CanvasTarget(handle)); return count; }
jboolean CanvasRestore(jlong handle) { if (CanvasSaveCount(handle) <= 1) return false; OH_Drawing_CanvasRestore(CanvasTarget(handle)); return true; }
void CanvasRestoreTo(jlong handle, jint count) { OH_Drawing_CanvasRestoreToCount(CanvasTarget(handle), count); }
void CanvasTranslate(jlong handle, jfloat x, jfloat y) { OH_Drawing_CanvasTranslate(CanvasTarget(handle), x, y); }
void CanvasScale(jlong handle, jfloat x, jfloat y) { OH_Drawing_CanvasScale(CanvasTarget(handle), x, y); }
void CanvasRotate(jlong handle, jfloat angle) { OH_Drawing_CanvasRotate(CanvasTarget(handle), angle, 0, 0); }
void CanvasSkew(jlong handle, jfloat x, jfloat y) { OH_Drawing_CanvasSkew(CanvasTarget(handle), x, y); }
void CanvasConcat(jlong handle, jlong matrix) { if (matrix) OH_Drawing_CanvasConcatMatrix(CanvasTarget(handle), Pointer<OH_Drawing_Matrix>(matrix)); }
void CanvasSetMatrix(jlong handle, jlong matrix) {
    if (matrix) OH_Drawing_CanvasSetMatrix(CanvasTarget(handle), Pointer<OH_Drawing_Matrix>(matrix));
    else OH_Drawing_CanvasResetMatrix(CanvasTarget(handle));
}
void CanvasGetMatrix(jlong handle, jlong matrix) {
    if (matrix) OH_Drawing_CanvasGetTotalMatrix(CanvasTarget(handle), Pointer<OH_Drawing_Matrix>(matrix));
}

using RectHandle = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>;
RectHandle LocalClip(jlong handle) {
    RectHandle rect(OH_Drawing_RectCreate(0, 0, 0, 0), OH_Drawing_RectDestroy);
    OH_Drawing_CanvasGetLocalClipBounds(CanvasTarget(handle), rect.get());
    return rect;
}
jboolean CanvasClip(jlong handle, jfloat x, jfloat y, jfloat r, jfloat b, jint op) {
    RectHandle rect(OH_Drawing_RectCreate(x, y, r, b), OH_Drawing_RectDestroy);
    // Android Region.Op.DIFFERENCE=0, INTERSECT=1; Canvas only permits these modern operations.
    OH_Drawing_CanvasClipRect(CanvasTarget(handle), rect.get(), op == 0 ? DIFFERENCE : INTERSECT, false);
    auto bounds = LocalClip(handle);
    return OH_Drawing_RectGetWidth(bounds.get()) > 0 && OH_Drawing_RectGetHeight(bounds.get()) > 0;
}
jboolean CanvasClipPath(jlong handle, jlong path, jint op) {
    OH_Drawing_CanvasClipPath(CanvasTarget(handle), GetGuestPathForDrawing(path),
                              op == 0 ? DIFFERENCE : INTERSECT, true);
    auto bounds = LocalClip(handle);
    return OH_Drawing_RectGetWidth(bounds.get()) > 0 && OH_Drawing_RectGetHeight(bounds.get()) > 0;
}
jboolean CanvasRejectPath(jlong handle, jlong path) {
    bool rejected = false;
    OH_Drawing_CanvasQuickRejectPath(CanvasTarget(handle), GetGuestPathForDrawing(path), &rejected);
    return rejected;
}
jboolean CanvasReject(jlong handle, jfloat x, jfloat y, jfloat r, jfloat b) {
    RectHandle rect(OH_Drawing_RectCreate(x, y, r, b), OH_Drawing_RectDestroy);
    bool rejected = false;
    OH_Drawing_CanvasQuickRejectRect(CanvasTarget(handle), rect.get(), &rejected);
    return rejected;
}
void CanvasColor(JNIEnv*, jclass, jlong handle, jint color, jint mode) {
    OH_Drawing_CanvasDrawColor(CanvasTarget(handle), static_cast<uint32_t>(color), static_cast<OH_Drawing_BlendMode>(mode));
}

jlong MakeAuditCanvas(JNIEnv* env, jclass, jint width, jint height)
{
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid vector audit dimensions");
        return 0;
    }
    auto target = std::make_shared<RasterCanvas>();
    const OH_Drawing_BitmapFormat format{COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
    if (target->bitmap && target->canvas) {
        OH_Drawing_BitmapBuild(target->bitmap.get(), width, height, &format);
        if (OH_Drawing_BitmapGetPixels(target->bitmap.get())) {
            OH_Drawing_CanvasBind(target->canvas.get(), target->bitmap.get());
            OH_Drawing_CanvasClear(target->canvas.get(), 0);
            const auto handle = Address(target.get());
            std::lock_guard<std::mutex> lock(canvasMutex);
            canvases.emplace(handle, std::move(target));
            return handle;
        }
    }
    Throw(env, "java/lang/OutOfMemoryError", "Cannot allocate a software Canvas");
    return 0;
}

jintArray ReadAuditPixels(JNIEnv* env, jclass, jlong address)
{
    auto target = FindCanvas(env, address);
    if (!target) return nullptr;
    auto* bitmap = target->bitmap.get();
    const uint32_t width = OH_Drawing_BitmapGetWidth(bitmap);
    const uint32_t height = OH_Drawing_BitmapGetHeight(bitmap);
    const auto* pixels = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap));
    uint32_t stride = 0;
    if (!pixels || OH_Drawing_BitmapGetRowBytes(bitmap, &stride) != 0 || stride < width * 4) {
        Throw(env, "java/lang/IllegalStateException", "Cannot read software Canvas pixels");
        return nullptr;
    }
    std::vector<jint> argb;
    argb.reserve(width * height);
    for (uint32_t y = 0; y < height; ++y) {
        const auto* row = pixels + y * stride;
        for (uint32_t x = 0; x < width; ++x) {
            const auto* rgba = row + x * 4;
            const auto a = static_cast<uint32_t>(rgba[3]);
            const auto toStraight = [a](uint32_t c) { return a ? std::min(255u, (c * 255 + a / 2) / a) : 0; };
            argb.push_back(static_cast<jint>((a << 24) | (toStraight(rgba[0]) << 16)
                    | (toStraight(rgba[1]) << 8) | toStraight(rgba[2])));
        }
    }
    jintArray result = env->NewIntArray(argb.size());
    if (result) env->SetIntArrayRegion(result, 0, argb.size(), argb.data());
    return result;
}

jfieldID rectLeft, rectTop, rectRight, rectBottom;

jboolean CanvasClipBounds(JNIEnv* env, jclass, jlong handle, jobject out) {
    auto bounds = LocalClip(handle);
    env->SetIntField(out, rectLeft, static_cast<jint>(std::floor(OH_Drawing_RectGetLeft(bounds.get()))));
    env->SetIntField(out, rectTop, static_cast<jint>(std::floor(OH_Drawing_RectGetTop(bounds.get()))));
    env->SetIntField(out, rectRight, static_cast<jint>(std::ceil(OH_Drawing_RectGetRight(bounds.get()))));
    env->SetIntField(out, rectBottom, static_cast<jint>(std::ceil(OH_Drawing_RectGetBottom(bounds.get()))));
    return OH_Drawing_RectGetWidth(bounds.get()) > 0 && OH_Drawing_RectGetHeight(bounds.get()) > 0;
}

// A window has a software raster target; SurfaceView owns separate child layers.
struct SessionState { std::atomic<bool> killed{false}; };
struct SoftwareSession { std::shared_ptr<SessionState> state = std::make_shared<SessionState>(); };

struct SoftwareLayer {
    int width, height;
    const bool window;
    // Only window roots carry a committed Android canvas. Hold it while covered
    // by a dialog so dismissal can restore the prior UI without a video poll.
    std::shared_ptr<OH_Drawing_Bitmap> committedUi;
    jint format = 0, flags = 0, layer = 0;
    bool hidden = false;
    std::shared_ptr<SessionState> session;
    std::weak_ptr<SoftwareLayer> parent, relativeTo;
    float x = 0, y = 0, alpha = 1, cornerRadius = 0;
    std::array<float, 4> matrix{1, 0, 0, 1};
    std::array<jint, 4> crop{0, 0, -1, -1};
    std::array<float, 3> color{0, 0, 0};
    std::vector<uint8_t> pixels;
    int pixelWidth = 0, pixelHeight = 0;
    uint64_t postedFrames = 0;
    float preferredRate = 0;
    bool fixedSource = false;
    bool receivedVideo = false;
    uint64_t copiedVideoFrames = 0;
    mutable uint64_t drawnVideoFrames = 0;
    mutable bool videoNeedsDraw = false;
    // The guest layer owns the consumer. The decoder holds a producer reference.
    std::shared_ptr<OH_NativeImage> receiver;
    OHNativeWindow* producerWindow = nullptr; // borrowed while the consumer exists
};

std::mutex layerMutex;
// The imported producer belongs to this cloud process. Only one guest video
// surface can own it. All other producers keep their independent consumer.
OHNativeWindow* cloudWindow = nullptr;
std::weak_ptr<SoftwareLayer> cloudProducer;
std::vector<std::weak_ptr<SoftwareLayer>> visibleRoots;
std::atomic<bool> layoutDirty{false};

struct VideoBounds {
    int32_t x=0, y=0, width=0, height=0;
    int32_t left=0, top=0, right=0, bottom=0;
};

std::vector<std::weak_ptr<SoftwareLayer>> childLayers;

struct LayerBarrier {
    std::weak_ptr<SoftwareLayer> layer;
    uint64_t frame;
};
struct LayerOperation {
    std::shared_ptr<SoftwareLayer> layer;
    std::function<void(SoftwareLayer&)> apply;
};
struct DeferredLayerOperation {
    std::weak_ptr<SoftwareLayer> target;
    LayerBarrier barrier;
    std::function<void(SoftwareLayer&)> apply;
};
std::vector<DeferredLayerOperation> deferredLayerOperations;

bool BarrierReady(const LayerBarrier& barrier) {
    auto layer = barrier.layer.lock();
    return !layer || layer->postedFrames >= barrier.frame || (layer->session && layer->session->killed);
}

void FlushDeferredLayerOperations() {
    // The caller holds layerMutex; a posted barrier frame becomes visible with its transaction.
    auto end = std::remove_if(deferredLayerOperations.begin(), deferredLayerOperations.end(), [](auto& operation) {
        auto target = operation.target.lock();
        if (!target) return true;
        if (!BarrierReady(operation.barrier)) return false;
        operation.apply(*target);
        return true;
    });
    deferredLayerOperations.erase(end, deferredLayerOperations.end());
}

void PurgePendingResources(JNIEnv*, jobject)
{
    std::lock_guard<std::mutex> lock(layerMutex);
    FlushDeferredLayerOperations();
    childLayers.erase(std::remove_if(childLayers.begin(), childLayers.end(),
        [](const auto& entry) { return entry.expired(); }), childLayers.end());
    if (childLayers.empty()) childLayers.shrink_to_fit();
    if (deferredLayerOperations.empty()) deferredLayerOperations.shrink_to_fit();
}

struct LayerPlacement {
    float x = 0, y = 0, sx = 1, sy = 1, alpha = 1;
    float left, top, right, bottom;
};

bool PlaceLayer(const SoftwareLayer& layer, const SoftwareLayer& root, LayerPlacement& out, int depth = 0) {
    if (&layer == &root) return true;
    if (depth > 32 || (layer.session && layer.session->killed) || layer.hidden || layer.alpha <= 0 || layer.matrix[1] != 0 || layer.matrix[2] != 0 ||
        layer.matrix[0] <= 0 || layer.matrix[3] <= 0) return false;
    auto parent = layer.parent.lock();
    if (!parent || !PlaceLayer(*parent, root, out, depth + 1)) return false;
    out.x += layer.x * out.sx;
    out.y += layer.y * out.sy;
    out.sx *= layer.matrix[0];
    out.sy *= layer.matrix[3];
    out.alpha *= layer.alpha;
    if (layer.crop[2] >= layer.crop[0] && layer.crop[3] >= layer.crop[1]) {
        out.left = std::max(out.left, out.x + layer.crop[0] * out.sx);
        out.top = std::max(out.top, out.y + layer.crop[1] * out.sy);
        out.right = std::min(out.right, out.x + layer.crop[2] * out.sx);
        out.bottom = std::min(out.bottom, out.y + layer.crop[3] * out.sy);
    }
    return out.left < out.right && out.top < out.bottom;
}

int64_t LayerZ(const SoftwareLayer& layer, const SoftwareLayer& root, int depth = 0) {
    if (&layer == &root || depth > 32) return 0;
    auto anchor = layer.relativeTo.lock();
    if (!anchor) anchor = layer.parent.lock();
    return layer.layer + (anchor ? LayerZ(*anchor, root, depth + 1) : 0);
}

struct PlacedLayer {
    std::shared_ptr<SoftwareLayer> layer;
    LayerPlacement placement;
    int64_t z;
    bool clearVideo = false;
};

// The host decoder may post while Android's View tree is idle. The native
// listener only marks work, never calls into ART or retains a guest view.
std::mutex videoWakeMutex;
std::condition_variable videoWake;
bool videoPending = false;

void RequestVideoComposition()
{
    {
        std::lock_guard<std::mutex> lock(videoWakeMutex);
        videoPending = true;
    }
    videoWake.notify_one();
}

void OnGuestVideoAvailable(void*)
{
    static std::atomic_flag seen = ATOMIC_FLAG_INIT;
    if (!seen.test_and_set()) std::puts("CLOUD: VIDEO_FRAME_AVAILABLE");
    RequestVideoComposition();
}

enum VideoStage : unsigned {
    NoBuffer, Acquired, ReferenceFailed, FencePending, InvalidHandle, NoCpuRead, UnsupportedFormat,
    NativeBufferFailed, MapFailed, InvalidPlanes, RgbaCopied, Nv12Copied, Nv21Copied, FirstVisible
};

void ReportVideoStage(VideoStage stage)
{
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_or(1u << stage) & (1u << stage)) return;
    constexpr const char* stages[] = {
        "VIDEO_BUFFER_EMPTY", "VIDEO_BUFFER_ACQUIRED", "VIDEO_BUFFER_REFERENCE_FAILED",
        "VIDEO_FENCE_PENDING", "VIDEO_BUFFER_INVALID", "VIDEO_BUFFER_NO_CPU_READ", "VIDEO_FORMAT_UNSUPPORTED",
        "VIDEO_BUFFER_CONVERSION_FAILED", "VIDEO_MAP_FAILED", "VIDEO_PLANES_INVALID",
        "VIDEO_RGBA_COPIED", "VIDEO_NV12_COPIED", "VIDEO_NV21_COPIED", "VIDEO_LAYER_COMPOSED"
    };
    std::puts(stages[stage]);
}

// Only process plane layouts explicitly described by the host. A decoder may
// use padded slice heights, so the chroma offset cannot be guessed from width.
bool CopySemiPlanarVideo(const uint8_t* base, size_t size, const OH_NativeBuffer_Planes& layout,
                         int w, int h, bool vu, std::vector<uint8_t>& dest)
{
    if (!base || w <= 0 || h <= 0 || w > 4096 || h > 4096 ||
        (w & 1) || (h & 1) || layout.planeCount < 2) return false;
    auto yPlane = layout.planes[0];
    auto uvPlane = layout.planes[1];
    // On this tablet the hardware decoder's MapPlanes reports the sample
    // spacing in rowStride and the row pitch in columnStride for both planes.
    // Only accept the complete transposed pair and still validate every range.
    if (yPlane.rowStride == 1 && uvPlane.rowStride == 2 &&
        yPlane.columnStride >= uint32_t(w) && uvPlane.columnStride >= uint32_t(w)) {
        std::swap(yPlane.rowStride, yPlane.columnStride);
        std::swap(uvPlane.rowStride, uvPlane.columnStride);
    }
    auto fits = [=](const OH_NativeBuffer_Plane& plane, int rows) {
        return plane.offset < size && plane.rowStride >= uint32_t(w) &&
            uint64_t(rows - 1) * plane.rowStride + w <= size - plane.offset;
    };
    if (yPlane.columnStride != 1 || uvPlane.columnStride != 2 ||
        !fits(yPlane, h) || !fits(uvPlane, h / 2) ||
        uvPlane.offset < yPlane.offset + uint64_t(h - 1) * yPlane.rowStride + w) return false;

    dest.resize(size_t(w) * h * 4);
    auto clamp = [](int c) { return static_cast<uint8_t>(std::clamp((c + 128) >> 8, 0, 255)); };
    for (int y = 0; y < h; ++y) {
        const auto* luma = base + yPlane.offset + size_t(y) * yPlane.rowStride;
        const auto* chroma = base + uvPlane.offset + size_t(y / 2) * uvPlane.rowStride;
        auto* out = dest.data() + size_t(y) * w * 4;
        for (int x = 0; x < w; x += 2, chroma += 2) {
            const int u = int(chroma[vu ? 1 : 0]) - 128;
            const int v = int(chroma[vu ? 0 : 1]) - 128;
            for (int i = 0; i < 2; ++i, out += 4) {
                const int value = 298 * (int(luma[x + i]) - 16);
                out[0] = clamp(value + 409 * v);
                out[1] = clamp(value - 100 * u - 208 * v);
                out[2] = clamp(value + 516 * u);
                out[3] = 255;
            }
        }
    }
    return true;
}

jboolean AuditVideoPlanes(JNIEnv*, jclass)
{
    OH_NativeBuffer_Planes planes{};
    planes.planeCount = 2;
    planes.planes[0] = {1, 4, 1};
    planes.planes[1] = {13, 4, 2};
    uint8_t fixture[] = {0, 16, 235, 0, 0, 81, 81, 0, 0, 0, 0, 0, 0, 128, 128};
    std::vector<uint8_t> pixels;
    if (!CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, false, pixels) ||
        pixels[0] != 0 || pixels[4] != 255 || pixels[7] != 255) return false;
    fixture[13] = 90;
    fixture[14] = 240;
    if (!CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, false, pixels) ||
        pixels[8] < 250 || pixels[9] > 2 || pixels[10] > 2) return false;
    std::swap(fixture[13], fixture[14]);
    if (!CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, true, pixels) ||
        pixels[8] < 250 || pixels[10] > 2) return false;
    if (CopySemiPlanarVideo(fixture, sizeof(fixture) - 1, planes, 2, 2, true, pixels)) return false;
    const auto expected = pixels;
    planes.planeCount = 3;
    planes.planes[0] = {1, 1, 4};
    planes.planes[1] = {13, 2, 4};
    planes.planes[2] = {14, 2, 4};
    if (!CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, true, pixels) || pixels != expected)
        return false;
    if (CopySemiPlanarVideo(fixture, sizeof(fixture) - 1, planes, 2, 2, true, pixels)) return false;
    planes.planes[1].offset = 5;
    if (CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, true, pixels)) return false;
    planes.planes[1] = {13, 4, 2};
    return !CopySemiPlanarVideo(fixture, sizeof(fixture), planes, 2, 2, true, pixels);
}


void DrawSoftwareLayer(OH_Drawing_Canvas* canvas, const PlacedLayer& item) {
    const auto& layer = *item.layer;
    const auto& p = item.placement;
    const bool colorLayer = (layer.flags & 0xf0000) == 0x20000;
    auto parent = layer.parent.lock();
    const int width = layer.width > 0 ? layer.width : (parent ? parent->width : 0);
    const int height = layer.height > 0 ? layer.height : (parent ? parent->height : 0);
    if (width <= 0 || height <= 0) return;
    RectHandle clip(OH_Drawing_RectCreate(p.left, p.top, p.right, p.bottom), OH_Drawing_RectDestroy);
    RectHandle dest(OH_Drawing_RectCreate(p.x, p.y, p.x + width * p.sx, p.y + height * p.sy), OH_Drawing_RectDestroy);
    OH_Drawing_CanvasSave(canvas);
    OH_Drawing_CanvasClipRect(canvas, clip.get(), INTERSECT, false);
    if (layer.cornerRadius > 0) {
        std::unique_ptr<OH_Drawing_RoundRect, decltype(&OH_Drawing_RoundRectDestroy)> round(
            OH_Drawing_RoundRectCreate(dest.get(), layer.cornerRadius * p.sx, layer.cornerRadius * p.sy),
            OH_Drawing_RoundRectDestroy);
        OH_Drawing_CanvasClipRoundRect(canvas, round.get(), INTERSECT, true);
    }
    Brush brush(OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    auto byte = [](float value) { return uint32_t(std::lround(std::clamp(value, 0.f, 1.f) * 255)); };
    // A direct SurfaceView still occupies a slot in the Android layer stack.
    // Clear the previously drawn resize background at that slot. Preserve the
    // crop, corner mask, all later controls and the dialog stack above the app.
    if (item.clearVideo) {
        OH_Drawing_BrushSetBlendMode(brush.get(), BLEND_MODE_CLEAR);
        OH_Drawing_CanvasAttachBrush(canvas, brush.get());
        OH_Drawing_CanvasDrawRect(canvas, dest.get());
        OH_Drawing_CanvasDetachBrush(canvas);
    } else if (colorLayer) {
        OH_Drawing_BrushSetColor(brush.get(), (byte(p.alpha) << 24) | (byte(layer.color[0]) << 16) |
            (byte(layer.color[1]) << 8) | byte(layer.color[2]));
        OH_Drawing_CanvasAttachBrush(canvas, brush.get());
        OH_Drawing_CanvasDrawRect(canvas, dest.get());
        OH_Drawing_CanvasDetachBrush(canvas);
    } else if (!layer.pixels.empty()) {
        // Composition holds layerMutex until this synchronous draw is finished.
        // Borrow the RGBA storage rather than copying another full video image.
        const uint32_t stride = uint32_t(layer.pixelWidth) * 4;
        if (layer.pixelWidth <= 0 || layer.pixelHeight <= 0 ||
            layer.pixels.size() < size_t(stride) * layer.pixelHeight) {
            OH_Drawing_CanvasRestore(canvas);
            return;
        }
        OH_Drawing_Image_Info info{layer.pixelWidth, layer.pixelHeight, COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
        std::unique_ptr<OH_Drawing_Bitmap, decltype(&OH_Drawing_BitmapDestroy)> bitmap(
            OH_Drawing_BitmapCreateFromPixels(&info, item.layer->pixels.data(), stride), OH_Drawing_BitmapDestroy);
        if (bitmap) {
            if (p.alpha < 1) {
                OH_Drawing_BrushSetAlpha(brush.get(), byte(p.alpha));
                OH_Drawing_CanvasSaveLayer(canvas, dest.get(), brush.get());
            }
            OH_Drawing_CanvasDrawBitmapRect(canvas, bitmap.get(), nullptr, dest.get(), nullptr);
            if (layer.videoNeedsDraw) {
                layer.videoNeedsDraw = false;
                switch (++layer.drawnVideoFrames) {
                    case 1: ReportVideoStage(FirstVisible); break;
                    case 2: std::puts("CLOUD: VIDEO_LAYER_SECOND"); break;
                    case 10: std::puts("CLOUD: VIDEO_LAYER_TEN"); break;
                    case 60: std::puts("CLOUD: VIDEO_LAYER_SIXTY"); break;
                    case 300: std::puts("CLOUD: VIDEO_LAYER_THREE_HUNDRED"); break;
                    default: break;
                }
            }
            if (p.alpha < 1) OH_Drawing_CanvasRestore(canvas);
        }
    }
    OH_Drawing_CanvasRestore(canvas);
}

// Consume only CPU-readable guest frames. Keep the previous layer if the producer
// has not posted a buffer yet, or the native format cannot be mapped safely.
void ReportVideoLayout(const OH_NativeBuffer_Planes& planes, int w, int h, size_t size)
{
    static std::atomic_flag seen = ATOMIC_FLAG_INIT;
    if (seen.test_and_set()) return;
    std::puts(planes.planeCount == 0 ? "VIDEO_LAYOUT_NONE" :
              planes.planeCount == 1 ? "VIDEO_LAYOUT_ONE" :
              planes.planeCount == 2 ? "VIDEO_LAYOUT_TWO" : "VIDEO_LAYOUT_MULTI");
    if (planes.planeCount < 2) return;
    const auto& y = planes.planes[0];
    const auto& uv = planes.planes[1];
    std::puts(y.columnStride == 1 && uv.columnStride == 2 ? "VIDEO_COLUMNS_STANDARD" :
              y.columnStride == 0 && uv.columnStride == 0 ? "VIDEO_COLUMNS_UNSPECIFIED" :
              y.rowStride == 1 && uv.rowStride == 2 ? "VIDEO_AXES_REVERSED" : "VIDEO_COLUMNS_OTHER");
    std::puts(y.rowStride >= uint32_t(w) && uv.rowStride >= uint32_t(w) ?
              "VIDEO_ROWS_FIT" : "VIDEO_ROWS_SHORT");
    std::puts(uv.offset <= y.offset ? "VIDEO_CHROMA_NO_OFFSET" :
              uv.offset < uint64_t(y.rowStride) * h ? "VIDEO_CHROMA_EARLY" :
              uv.offset >= size ? "VIDEO_CHROMA_OUTSIDE" : "VIDEO_CHROMA_SEPARATE");
    std::puts(uv.offset < size && uint64_t(uv.rowStride) * (h / 2 - 1) + w <= size - uv.offset ?
              "VIDEO_CHROMA_FITS" : "VIDEO_CHROMA_TRUNCATED");
}

void UpdateGuestVideoLayer(SoftwareLayer& layer)
{
    auto* image = layer.receiver.get();
    if (!image) return;
    OHNativeWindowBuffer* item = nullptr;
    int fence = -1;
    if (OH_NativeImage_AcquireNativeWindowBuffer(image, &item, &fence) != 0) return ReportVideoStage(NoBuffer);
    ReportVideoStage(Acquired);
    struct Release {
        OH_NativeImage* owner;
        OHNativeWindowBuffer* item;
        int fence;
        ~Release() {
            OH_NativeImage_ReleaseNativeWindowBuffer(owner, item, fence);
            OH_NativeWindow_NativeObjectUnreference(item);
        }
    };
    if (OH_NativeWindow_NativeObjectReference(item) != 0) {
        ReportVideoStage(ReferenceFailed);
        OH_NativeImage_ReleaseNativeWindowBuffer(image, item, fence);
        return;
    }
    Release release{image, item, fence};
    if (fence >= 0) {
        pollfd readable{fence, POLLIN, 0};
        if (poll(&readable, 1, 4) != 1 || !(readable.revents & POLLIN)) {
            RequestVideoComposition();
            return ReportVideoStage(FencePending);
        }
        close(fence);
        release.fence = -1;
    }
    auto* handle = OH_NativeWindow_GetBufferHandleFromNative(item);
    if (!handle || handle->width <= 0 || handle->height <= 0 || handle->width > 4096 || handle->height > 4096 ||
        handle->size <= 0 || handle->stride <= 0) return ReportVideoStage(InvalidHandle);
    if (!(handle->usage & (NATIVEBUFFER_USAGE_CPU_READ | NATIVEBUFFER_USAGE_CPU_READ_OFTEN)))
        return ReportVideoStage(NoCpuRead);
    const int w = handle->width, h = handle->height;
    const bool rgba = handle->format == NATIVEBUFFER_PIXEL_FMT_RGBA_8888;
    const bool bgra = handle->format == NATIVEBUFFER_PIXEL_FMT_BGRA_8888;
    const bool nv12 = handle->format == NATIVEBUFFER_PIXEL_FMT_YCBCR_420_SP;
    const bool nv21 = handle->format == NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP;
    if (!rgba && !bgra && !nv12 && !nv21) return ReportVideoStage(UnsupportedFormat);
    OH_NativeBuffer* native = nullptr;
    if (OH_NativeBuffer_FromNativeWindowBuffer(item, &native) != 0 || !native)
        return ReportVideoStage(NativeBufferFailed);
    void* mapped = nullptr;
    OH_NativeBuffer_Planes planes{};
    const bool yuv = nv12 || nv21;
    const int rc = yuv ? OH_NativeBuffer_MapPlanes(native, &mapped, &planes) : OH_NativeBuffer_Map(native, &mapped);
    if (rc != 0) return ReportVideoStage(MapFailed);
    struct Unmap {
        OH_NativeBuffer* buffer;
        ~Unmap() { OH_NativeBuffer_Unmap(buffer); }
    } unmap{native};
    if (!mapped) return ReportVideoStage(MapFailed);
    if (yuv) {
        ReportVideoLayout(planes, w, h, handle->size);
        if (!CopySemiPlanarVideo(static_cast<const uint8_t*>(mapped), handle->size, planes, w, h, nv21, layer.pixels))
            return ReportVideoStage(InvalidPlanes);
        ReportVideoStage(nv12 ? Nv12Copied : Nv21Copied);
    } else {
        if (handle->stride < w * 4 || uint64_t(handle->stride) * h > uint64_t(handle->size))
            return ReportVideoStage(InvalidHandle);
        layer.pixels.resize(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y) {
            auto* dest = layer.pixels.data() + size_t(y) * w * 4;
            auto* src = static_cast<const uint8_t*>(mapped) + size_t(y) * handle->stride;
            std::memcpy(dest, src, size_t(w) * 4);
            if (bgra) {
                for (int x = 0; x < w; ++x) std::swap(dest[4 * x], dest[4 * x + 2]);
            }
        }
        ReportVideoStage(RgbaCopied);
    }
    // The guest root may repaint the same video frame many times while the
    // loading dialog animates. Count only newly acquired decoder images.
    layer.videoNeedsDraw = true;
    switch (++layer.copiedVideoFrames) {
        case 1: std::puts("CLOUD: GUEST_VIDEO_FIRST_BUFFER_COPIED"); break;
        case 2: std::puts("CLOUD: GUEST_VIDEO_BUFFER_SECOND"); break;
        case 10: std::puts("CLOUD: GUEST_VIDEO_BUFFER_TEN"); break;
        case 60: std::puts("CLOUD: GUEST_VIDEO_BUFFER_SIXTY"); break;
        case 300: std::puts("CLOUD: GUEST_VIDEO_BUFFER_THREE_HUNDRED"); break;
        default: break;
    }
    layer.receivedVideo = true;
    layer.pixelWidth = w;
    layer.pixelHeight = h;
    ++layer.postedFrames;

}

std::unique_ptr<RasterCanvas> ComposeWindowLayers(const SoftwareLayer& root, OH_Drawing_Bitmap* window,
                                                  int width, int height, bool videoOnly = false,
                                                  VideoBounds* bounds = nullptr) {
    std::lock_guard<std::mutex> lock(layerMutex);
    // A dialog post targets its own ViewRoot. Resolve the video owner first,
    // then collect the owner's resize layer, SurfaceView slot and controls even
    // if the most recently locked Android canvas belongs to a different root.
    struct WindowPass {
        const SoftwareLayer* root;
        OH_Drawing_Bitmap* ui;
        std::vector<PlacedLayer> children;
    };
    auto producer = cloudProducer.lock();
    std::vector<std::shared_ptr<SoftwareLayer>> roots;
    std::vector<WindowPass> passes;
    if (producer && bounds) {
        for (const auto& entry : visibleRoots) {
            if (auto candidate = entry.lock()) roots.emplace_back(std::move(candidate));
        }
    }
    auto appendWindow = [&](const SoftwareLayer& candidate, OH_Drawing_Bitmap* bitmap) {
        if (candidate.width != width || candidate.height != height) return;
        if (passes.empty()) {
            LayerPlacement p{0, 0, 1, 1, 1, 0, 0, float(width), float(height)};
            if (!PlaceLayer(*producer, candidate, p)) return;
            const int w = producer->width > 0 ? producer->width : width;
            const int h = producer->height > 0 ? producer->height : height;
            auto round = [](float value) { return int32_t(std::lround(value)); };
            *bounds = {round(p.x), round(p.y), round(w * p.sx), round(h * p.sy),
                       round(p.left), round(p.top), round(p.right), round(p.bottom)};
        }
        passes.push_back({&candidate, bitmap, {}});
    };
    if (producer && bounds) {
        for (const auto& candidate : roots) {
            auto* bitmap = candidate.get() == &root ? window : candidate->committedUi.get();
            appendWindow(*candidate, bitmap);
        }
        if (roots.empty()) appendWindow(root, window);
    }
    if (passes.empty()) passes.push_back({&root, window, {}});
    if (videoOnly && producer) return nullptr;

    bool needsVideo = false;
    bool shrink = false;
    for (auto& pass : passes) {
        for (const auto& weak : childLayers) {
            auto layer = weak.lock();
            if (!layer) continue;
            LayerPlacement p{0, 0, 1, 1, 1, 0, 0, float(width), float(height)};
            if (!PlaceLayer(*layer, *pass.root, p)) continue;
            const auto depth = LayerZ(*layer, *pass.root);
            if (layer == producer) {
                pass.children.push_back({layer, p, depth, true});
                continue;
            }
            if (layer->receiver) UpdateGuestVideoLayer(*layer);
            if (layer->pixels.empty() && (layer->flags & 0xf0000) != 0x20000) continue;
            pass.children.push_back({layer, p, depth});
            needsVideo |= layer->videoNeedsDraw;
            shrink |= layer->receiver && layer->receivedVideo;
        }
        std::stable_sort(pass.children.begin(), pass.children.end(),
            [](const auto& a, const auto& b) { return a.z < b.z; });
    }
    if (passes.size() == 1 && passes.front().children.empty() && passes.front().ui == window) return nullptr;
    if (videoOnly && !needsVideo) return nullptr;
    // Preserve the guest window and all input coordinates. Only shrink the
    // software transport while a decoded video surface is actually visible.
    int outWidth = width, outHeight = height;
    constexpr int maxVideoEdge = 1280;
    if (std::max(width, height) > maxVideoEdge && shrink) {
        const int edge = std::max(width, height);
        outWidth = std::max(1, (width * maxVideoEdge + edge / 2) / edge);
        outHeight = std::max(1, (height * maxVideoEdge + edge / 2) / edge);
        static std::atomic_flag announced = ATOMIC_FLAG_INIT;
        if (!announced.test_and_set()) std::puts("CLOUD: VIDEO_COMPACT_SURFACE");
    }
    auto result = std::make_unique<RasterCanvas>();
    const OH_Drawing_BitmapFormat format{COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
    OH_Drawing_BitmapBuild(result->bitmap.get(), outWidth, outHeight, &format);
    if (!OH_Drawing_BitmapGetPixels(result->bitmap.get())) return nullptr;
    auto* canvas = result->canvas.get();
    OH_Drawing_CanvasBind(canvas, result->bitmap.get());
    OH_Drawing_CanvasClear(canvas, 0);
    if (outWidth != width || outHeight != height)
        OH_Drawing_CanvasScale(canvas, float(outWidth) / width, float(outHeight) / height);
    // Keep the full stack of each Android window together. A lower window
    // cannot punch through the contents of a later modal window.
    for (const auto& pass : passes) {
        for (const auto& item : pass.children) if (item.z < 0) DrawSoftwareLayer(canvas, item);
        if (pass.ui) OH_Drawing_CanvasDrawBitmap(canvas, pass.ui, 0, 0);
        for (const auto& item : pass.children) if (item.z >= 0) DrawSoftwareLayer(canvas, item);
    }
    return result;
}

struct WindowBuffer {
    std::shared_ptr<SoftwareLayer> layer;
    bool audit;
    std::atomic<unsigned> refs{1};
    std::atomic<uint32_t> frame{0};
    jlong lockedCanvas = 0;
    int lockedWidth = 0, lockedHeight = 0;
    bool producerConnected = false;
};

// A software lock always allocates a new bitmap. Keep the last fully committed
// overlay alive so decoder callbacks do not force a full ART View traversal.
struct WindowOverlay {
    std::weak_ptr<SoftwareLayer> root;
    std::shared_ptr<OH_Drawing_Bitmap> bitmap;
    int width = 0, height = 0;
    uint32_t sequence = 0;
};
std::mutex publicationMutex;
WindowOverlay pendingOverlay, committedOverlay;
std::atomic<uint32_t> windowFrameSequence{0};
jfieldID canvasHandle, controlHandle, controlWidth, controlHeight, sessionHandle;
void SetVisibleWindows(JNIEnv* env, jclass, jobjectArray windows) {
    std::vector<std::weak_ptr<SoftwareLayer>> ordered;
    for (jsize i=0; i<env->GetArrayLength(windows); ++i) {
        auto control=env->GetObjectArrayElement(windows,i);
        if (!control) continue;
        auto handle=env->GetLongField(control,controlHandle);
        if (handle) ordered.emplace_back(Pointer<WindowBuffer>(handle)->layer);
        env->DeleteLocalRef(control);
    }
    std::lock_guard<std::mutex> lock(layerMutex);
    visibleRoots=std::move(ordered);
    if (!cloudProducer.expired()) {
        layoutDirty=true;
        RequestVideoComposition();
    }
}

jmethodID assignControl;

void RetainWindow(jlong handle) { if (handle) ++Pointer<WindowBuffer>(handle)->refs; }
void ReleaseWindow(JNIEnv*, jclass, jlong handle) {
    if (handle && --Pointer<WindowBuffer>(handle)->refs == 0) delete Pointer<WindowBuffer>(handle);
}
OHNativeWindow* OpenVideoWindow(SoftwareLayer& layer)
{
    if (!layer.receiver) {
        auto image = std::shared_ptr<OH_NativeImage>(OH_ConsumerSurface_Create(), [](OH_NativeImage* handle) {
            if (handle) OH_NativeImage_Destroy(&handle);
        });
        if (!image || OH_ConsumerSurface_SetDefaultUsage(image.get(), NATIVEBUFFER_USAGE_CPU_READ | NATIVEBUFFER_USAGE_HW_TEXTURE) != 0
                || OH_ConsumerSurface_SetDefaultSize(image.get(), layer.width, layer.height) != 0) {
            std::puts("CLOUD: SDK_NATIVE_WINDOW_FAILED");
            return nullptr;
        }
        OH_OnFrameAvailableListener listener{nullptr, OnGuestVideoAvailable};
        if (OH_NativeImage_SetOnFrameAvailableListener(image.get(), listener) != 0)
            std::puts("CLOUD: VIDEO_LISTENER_FAILED");
        layer.receiver = std::move(image);
        std::puts("CLOUD: SDK_NATIVE_WINDOW_CREATED");
    }
    auto* window = OH_NativeImage_AcquireNativeWindow(layer.receiver.get());
    layer.producerWindow = window;
    return window && OH_NativeWindow_NativeObjectReference(window) == 0 ? window : nullptr;
}

// Surface acquisition can be part of SDK probing. Keep Android's producer
// independent until a decoder actually requests this particular Surface.
OHNativeWindow* SelectVideoTarget(OHNativeWindow* source, bool bind)
{
    std::lock_guard<std::mutex> lock(layerMutex);
    if (!cloudWindow || !source) return nullptr;
    auto owner = cloudProducer.lock();
    if (!bind) {
        if (owner && owner->producerWindow == source) {
            cloudProducer.reset();
            layoutDirty = true;
            RequestVideoComposition();
        }
        return nullptr;
    }
    for (auto& weak : childLayers) {
        auto layer = weak.lock();
        if (!layer || layer->producerWindow != source || !layer->parent.lock()) continue;
        if (layer->session && layer->session->killed) return nullptr;
        if (owner && owner != layer && !(owner->session && owner->session->killed)) return nullptr;
        if (OH_NativeWindow_NativeObjectReference(cloudWindow)) return nullptr;
        cloudProducer = layer;
        layoutDirty = true;
        RequestVideoComposition();
        return cloudWindow;
    }
    return nullptr;
}

OHNativeWindow* AcquireGuestWindow(JNIEnv* env, jobject surface)
{
    jclass cls = env->FindClass("android/view/Surface");
    if (!cls) return nullptr;
    if (!env->IsInstanceOf(surface, cls)) { env->DeleteLocalRef(cls); return nullptr; }
    jfieldID field = env->GetFieldID(cls, "mNativeObject", "J");
    jfieldID lockField = env->GetFieldID(cls, "mLock", "Ljava/lang/Object;");
    env->DeleteLocalRef(cls);
    if (!field || !lockField) return nullptr;
    jobject guard = env->GetObjectField(surface, lockField);
    if (!guard || env->MonitorEnter(guard) != JNI_OK) return nullptr;
    auto* owner = Pointer<WindowBuffer>(env->GetLongField(surface, field));
    auto layer = owner ? owner->layer : nullptr;
    env->MonitorExit(guard);
    env->DeleteLocalRef(guard);
    if (!layer) return nullptr;

    std::lock_guard<std::mutex> lock(layerMutex);
    if ((layer->session && layer->session->killed) || layer->width <= 0 || layer->height <= 0) return nullptr;
    std::puts("CLOUD: GUEST_SURFACE_ACQUIRED");
    return OpenVideoWindow(*layer);
}

jlong SurfaceHandle(JNIEnv*, jclass, jlong handle) { return handle; }
jboolean IsSurfaceValid(JNIEnv*, jclass, jlong handle) {
    if (!handle) return false;
    auto& session = Pointer<WindowBuffer>(handle)->layer->session;
    return !session || !session->killed;
}
jlong CopySurface(JNIEnv*, jclass, jlong handle) { RetainWindow(handle); return handle; }
jlong GetSurface(JNIEnv*, jclass, jlong current, jlong control) {
    if (current != control) RetainWindow(control);
    return control;
}
jint SetSurfaceFrameRate(JNIEnv*, jclass, jlong handle, jfloat rate, jint compatibility)
{
    // Android 11 accepts DEFAULT and FIXED_SOURCE. Zero removes a previous hint.
    if (!handle || !std::isfinite(rate) || rate < 0 || (compatibility != 0 && compatibility != 1))
        return -EINVAL;
    std::lock_guard<std::mutex> lock(layerMutex);
    auto& layer = *Pointer<WindowBuffer>(handle)->layer;
    if (layer.session && layer.session->killed) return -ENODEV;
    layer.preferredRate = rate;
    layer.fixedSource = compatibility == 1;
    std::puts(rate == 0 ? "CLOUD: SURFACE_RATE_CLEARED" : "CLOUD: SURFACE_RATE_REQUESTED");
    return 0;
}
jlong NextSurfaceFrame(JNIEnv*, jclass, jlong handle) { return Pointer<WindowBuffer>(handle)->frame + 1; }
jint SurfaceWidth(JNIEnv*, jclass, jlong handle) {
    std::lock_guard<std::mutex> lock(layerMutex);
    return Pointer<WindowBuffer>(handle)->layer->width;
}
jint SurfaceHeight(JNIEnv*, jclass, jlong handle) {
    std::lock_guard<std::mutex> lock(layerMutex);
    return Pointer<WindowBuffer>(handle)->layer->height;
}
jint ForceSurfaceDisconnect(JNIEnv*, jclass, jlong handle) {
    if (!handle) return -EINVAL;
    auto& buffer = *Pointer<WindowBuffer>(handle);
    if (buffer.lockedCanvas) return -EBUSY;
    buffer.producerConnected = false;
    std::printf("CLOUD: SOFTWARE_SURFACE_DISCONNECTED frame=%u\n", buffer.frame.load());
    return 0;
}

void AttachSurface(JNIEnv* env, jclass, jobject control, jint width, jint height, jboolean audit) {
    jlong old = env->GetLongField(control, controlHandle);
    if (old && SurfaceWidth(env, nullptr, old) == width && SurfaceHeight(env, nullptr, old) == height) return;
    auto* buffer = new WindowBuffer{std::make_shared<SoftwareLayer>(SoftwareLayer{width, height, true}), bool(audit)};
    env->SetIntField(control, controlWidth, width);
    env->SetIntField(control, controlHeight, height);
    jstring caller = env->NewStringUTF("GuestWindowService.relayout");
    env->CallVoidMethod(control, assignControl, Address(buffer), caller);
    env->DeleteLocalRef(caller);
}

jlong LockSurface(JNIEnv* env, jclass, jlong handle, jobject canvas, jobject dirty) {
    if (!IsSurfaceValid(env, nullptr, handle)) {
        Throw(env, "java/lang/IllegalStateException", "Surface session is disconnected");
        return 0;
    }
    auto& buffer = *Pointer<WindowBuffer>(handle);
    const jlong targetHandle = env->GetLongField(canvas, canvasHandle);
    auto target = FindCanvas(env, targetHandle);
    if (!target) return 0;
    if (buffer.lockedCanvas) {
        Throw(env, "java/lang/IllegalStateException", "Guest Surface is already locked");
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        buffer.lockedWidth = buffer.layer->width;
        buffer.lockedHeight = buffer.layer->height;
    }
    if (buffer.lockedWidth <= 0 || buffer.lockedHeight <= 0) {
        Throw(env, "java/lang/IllegalArgumentException", "Surface has no buffer dimensions");
        return 0;
    }
    // Full redraw on lock, so no previous-frame preservation or partial dirty history is required.
    target->canvas.reset(OH_Drawing_CanvasCreate());
    target->bitmap.reset(OH_Drawing_BitmapCreate(), OH_Drawing_BitmapDestroy);
    const OH_Drawing_BitmapFormat format{COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
    OH_Drawing_BitmapBuild(target->bitmap.get(), buffer.lockedWidth, buffer.lockedHeight, &format);
    if (!OH_Drawing_BitmapGetPixels(target->bitmap.get())) {
        Throw(env, "android/view/Surface$OutOfResourcesException", "Guest window bitmap allocation failed");
        return 0;
    }
    OH_Drawing_CanvasBind(target->canvas.get(), target->bitmap.get());
    OH_Drawing_CanvasClear(target->canvas.get(), 0);
    if (dirty) {
        env->SetIntField(dirty, rectLeft, 0); env->SetIntField(dirty, rectTop, 0);
        env->SetIntField(dirty, rectRight, buffer.lockedWidth); env->SetIntField(dirty, rectBottom, buffer.lockedHeight);
    }
    buffer.lockedCanvas = targetHandle;
    buffer.producerConnected = true;
    RetainWindow(handle);
    return handle;
}

std::string FramePath(const char* suffix, bool audit = false) {
    const char* root = std::getenv("ANDROID_DATA");
    return root ? std::string(root) + (audit ? "/window-audit." : "/window-frame.") + suffix : std::string();
}

bool WriteWindowFrame(const std::string& tmp, const uint8_t* pixels, uint32_t stride,
                      int logicalWidth, int logicalHeight, uint32_t sequence, OH_Drawing_Bitmap* bitmap,
                      const VideoBounds& video = {})
{
    const int width = OH_Drawing_BitmapGetWidth(bitmap);
    const int height = OH_Drawing_BitmapGetHeight(bitmap);
    if (width <= 0 || height <= 0 || stride < uint32_t(width) * 4) return false;
    FILE* file = std::fopen(tmp.c_str(), "wb");
    if (!file) return false;
    // V1 is still used for full-resolution UI and the existing pixel audits.
    // V2 appends the physical image size, keeping logical dimensions for touch.
    const bool scaled = width != logicalWidth || height != logicalHeight;
    const bool direct = video.width > 0 && video.height > 0;
    const uint32_t header[] = {direct ? 0x33465747u : scaled ? 0x32465747u : 0x31465747u, uint32_t(logicalWidth),
        uint32_t(logicalHeight), uint32_t(getpid()), sequence, uint32_t(width), uint32_t(height)};
    const size_t headerSize = (direct || scaled) ? sizeof(header) : 5 * sizeof(uint32_t);
    bool ok = std::fwrite(header, headerSize, 1, file) == 1;
    static_assert(sizeof(VideoBounds)==8*sizeof(int32_t));
    if (ok && direct) ok = std::fwrite(&video, sizeof(video), 1, file)==1;
    const size_t rowBytes = size_t(width) * 4;
    if (ok && stride == rowBytes) {
        ok = std::fwrite(pixels, rowBytes, height, file) == size_t(height);
    } else {
        for (int y = 0; ok && y < height; ++y) {
            ok = std::fwrite(pixels + size_t(y) * stride, rowBytes, 1, file) == 1;
        }
    }
    ok = std::fclose(file) == 0 && ok;
    if (!ok) std::remove(tmp.c_str());
    return ok;
}

void PostSurface(JNIEnv* env, jclass, jlong handle, jobject canvas) {
    auto& buffer = *Pointer<WindowBuffer>(handle);
    jlong targetHandle = env->GetLongField(canvas, canvasHandle);
    if (!buffer.producerConnected || buffer.lockedCanvas != targetHandle) {
        Throw(env, "java/lang/IllegalArgumentException", "Surface/Canvas lock mismatch");
        return;
    }
    buffer.lockedCanvas = 0;
    auto target = FindCanvas(env, targetHandle);
    if (!target) return;
    const int width = buffer.lockedWidth, height = buffer.lockedHeight;
    auto* bitmap = target->bitmap.get();
    auto* pixels = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap));
    uint32_t stride = 0;
    if (!pixels || OH_Drawing_BitmapGetRowBytes(bitmap, &stride) != 0
        || stride < uint32_t(width) * 4) return;
    if (!buffer.layer->window) {
        std::lock_guard<std::mutex> lock(layerMutex);
        auto& layer = *buffer.layer;
        layer.pixels.resize(size_t(width) * height * 4);
        for (int y = 0; y < height; ++y) {
            std::memcpy(layer.pixels.data() + size_t(y) * width * 4, pixels + size_t(y) * stride, size_t(width) * 4);
        }
        layer.pixelWidth = width;
        layer.pixelHeight = height;
        const uint32_t frame = ++buffer.frame;
        layer.postedFrames = frame;
        FlushDeferredLayerOperations();
        std::printf("CLOUD: CHILD_SURFACE_BUFFER_POST size=%dx%d frame=%u\n", width, height, frame);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        buffer.layer->postedFrames = ++buffer.frame;
        FlushDeferredLayerOperations();
    }
    VideoBounds video;
    auto composition = ComposeWindowLayers(*buffer.layer, bitmap, width, height, false, &video);
    if (composition) {
        bitmap = composition->bitmap.get();
        pixels = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap));
        if (!pixels || OH_Drawing_BitmapGetRowBytes(bitmap, &stride) != 0 || stride < uint32_t(OH_Drawing_BitmapGetWidth(bitmap)) * 4) return;
    }
    const auto path = FramePath("pending", buffer.audit);
    const auto tmp = FramePath("tmp", buffer.audit);
    const uint32_t sequence = buffer.audit ? buffer.frame.load() : ++windowFrameSequence;
    if (!WriteWindowFrame(tmp, pixels, stride, width, height, sequence, bitmap, video)) return;
    std::lock_guard<std::mutex> lock(publicationMutex);
    if (std::rename(tmp.c_str(), path.c_str()) == 0) {
        if (!buffer.audit) pendingOverlay = {buffer.layer, target->bitmap, width, height, sequence};
        std::puts("CLOUD: WINDOW_SOFTWARE_BUFFER_POST");
    } else std::remove(tmp.c_str());
}

// Called on a dedicated guest thread. Never block the decoder listener or
// dispatch input from this thread. Only publish against the same committed UI.
void RefreshVideoSurface(JNIEnv*, jclass)
{
    {
        std::unique_lock<std::mutex> lock(videoWakeMutex);
        if (!videoWake.wait_for(lock, std::chrono::milliseconds(100), [] { return videoPending; })) return;
        videoPending = false;
    }
    WindowOverlay overlay;
    {
        std::lock_guard<std::mutex> lock(publicationMutex);
        if (pendingOverlay.bitmap) return;
        overlay = committedOverlay;
    }
    auto root = overlay.root.lock();
    if (!root || !overlay.bitmap) return;
    VideoBounds video;
    const bool layout = layoutDirty.exchange(false);
    auto image = ComposeWindowLayers(*root, overlay.bitmap.get(), overlay.width, overlay.height, !layout, &video);
    if (!image && !layout) return;
    auto* bitmap = image ? image->bitmap.get() : overlay.bitmap.get();
    const auto* pixels = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap));
    uint32_t stride = 0;
    if (!pixels || OH_Drawing_BitmapGetRowBytes(bitmap, &stride) != 0 ||
        stride < uint32_t(OH_Drawing_BitmapGetWidth(bitmap)) * 4) return;
    const std::string tmp = FramePath("video");
    const auto sequence = ++windowFrameSequence;
    if (!WriteWindowFrame(tmp, pixels, stride, overlay.width, overlay.height, sequence, bitmap, video)) return;
    std::lock_guard<std::mutex> lock(publicationMutex);
    if (pendingOverlay.bitmap || committedOverlay.sequence != overlay.sequence ||
        std::rename(tmp.c_str(), FramePath("rgba").c_str()) != 0) {
        std::remove(tmp.c_str());
    } else {
        std::puts("CLOUD: VIDEO_ONLY_FRAME_COMMITTED");
    }
}

jboolean CommitSurface(JNIEnv* env, jclass) {
    // ViewRootImpl calls finishDrawing after a completed traversal. A partial draw (even though
    // unlockCanvasAndPost runs in a finally block) must never become the visible host frame.
    std::lock_guard<std::mutex> lock(publicationMutex);
    if (!pendingOverlay.bitmap) return JNI_FALSE;
    if (std::rename(FramePath("pending").c_str(), FramePath("rgba").c_str()) != 0) {
        if (errno == ENOENT) {
            pendingOverlay = {};
            return JNI_FALSE;
        }
        Throw(env, "java/lang/IllegalStateException", "Cannot commit guest software buffer");
        return JNI_FALSE;
    }
    committedOverlay = std::move(pendingOverlay);
    if (auto layer = committedOverlay.root.lock()) {
        std::lock_guard<std::mutex> guard(layerMutex);
        if (cloudWindow) layer->committedUi = committedOverlay.bitmap;
    }
    std::puts("CLOUD: WINDOW_SOFTWARE_FRAME_COMMITTED");
    return JNI_TRUE;
}

struct SoftwareTransaction {
    std::vector<LayerOperation> operations;
    std::unordered_map<SoftwareLayer*, LayerBarrier> barriers;
};
jlong CreateSession(JNIEnv*, jclass) { return Address(new SoftwareSession()); }
void DestroySession(JNIEnv*, jclass, jlong handle) { delete Pointer<SoftwareSession>(handle); }
void KillSession(JNIEnv*, jclass, jlong handle) {
    if (handle) Pointer<SoftwareSession>(handle)->state->killed = true;
}
jlong CreateControl(JNIEnv* env, jclass, jobject session, jstring name, jint width, jint height,
                    jint format, jint flags, jlong parent, jobject) {
    if (width < 0 || height < 0) {
        Throw(env, "java/lang/IllegalArgumentException", "Negative SurfaceControl dimensions");
        return 0;
    }
    auto layer = std::make_shared<SoftwareLayer>(SoftwareLayer{width, height, false});
    if (session) {
        jlong handle = env->GetLongField(session, sessionHandle);
        if (!handle || Pointer<SoftwareSession>(handle)->state->killed) {
            Throw(env, "java/lang/IllegalStateException", "Surface session is disconnected");
            return 0;
        }
        layer->session = Pointer<SoftwareSession>(handle)->state;
    }
    layer->format = format;
    layer->flags = flags;
    layer->hidden = (flags & 0x4) != 0; // SurfaceControl.Builder.HIDDEN
    if (parent) layer->parent = Pointer<WindowBuffer>(parent)->layer;
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        childLayers.erase(std::remove_if(childLayers.begin(), childLayers.end(),
            [](const auto& entry) { return entry.expired(); }), childLayers.end());
        childLayers.emplace_back(layer);
    }
    const char* label = name ? env->GetStringUTFChars(name, nullptr) : nullptr;
    std::printf("CLOUD: CHILD_SURFACE_CONTROL_CREATE name=%s size=%dx%d flags=0x%x\n",
                label ? label : "", width, height, flags);
    if (label) env->ReleaseStringUTFChars(name, label);
    return Address(new WindowBuffer{std::move(layer), false});
}

jlong CreateTransaction(JNIEnv*, jclass) { return Address(new SoftwareTransaction()); }
void DestroyTransaction(void* handle) { delete static_cast<SoftwareTransaction*>(handle); }
jlong TransactionFinalizer(JNIEnv*, jclass) { return Address(&DestroyTransaction); }
void ApplyTransaction(JNIEnv*, jclass, jlong transaction, jboolean) {
    auto& tx = *Pointer<SoftwareTransaction>(transaction);
    std::lock_guard<std::mutex> lock(layerMutex);
    FlushDeferredLayerOperations();
    for (auto& operation : tx.operations) {
        auto barrier = tx.barriers.find(operation.layer.get());
        if (barrier != tx.barriers.end() && !BarrierReady(barrier->second)) {
            deferredLayerOperations.push_back({operation.layer, barrier->second, std::move(operation.apply)});
        } else {
            operation.apply(*operation.layer);
        }
    }
    tx.operations.clear();
    tx.barriers.clear();
    if (!cloudProducer.expired()) {
        layoutDirty = true;
        RequestVideoComposition();
    }
}
template<typename Operation>
void QueueLayerOperation(jlong transaction, jlong control, Operation apply) {
    auto layer = Pointer<WindowBuffer>(control)->layer;
    Pointer<SoftwareTransaction>(transaction)->operations.push_back({std::move(layer), std::move(apply)});
}
void MergeTransactions(JNIEnv*, jclass, jlong transaction, jlong other) {
    if (transaction == other) return;
    auto& dst = *Pointer<SoftwareTransaction>(transaction);
    auto& src = *Pointer<SoftwareTransaction>(other);
    for (auto& operation : src.operations) dst.operations.emplace_back(std::move(operation));
    for (auto& entry : src.barriers) dst.barriers.insert_or_assign(entry.first, entry.second);
    src.operations.clear();
    src.barriers.clear();
}
void DeferControlTransaction(JNIEnv*, jclass, jlong transaction, jlong control, jlong barrier, jlong frame) {
    auto& tx = *Pointer<SoftwareTransaction>(transaction);
    auto& target = Pointer<WindowBuffer>(control)->layer;
    if (!barrier || frame <= 0) { tx.barriers.erase(target.get()); return; }
    tx.barriers.insert_or_assign(target.get(), LayerBarrier{Pointer<WindowBuffer>(barrier)->layer, uint64_t(frame)});
}
void SetControlFlags(JNIEnv*, jclass, jlong tx, jlong control, jint flags, jint mask) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) {
        // Transaction visibility uses bit 1, while the creation HIDDEN flag is bit 4.
        if (mask & 1) layer.hidden = (flags & 1) != 0;
    });
}
void SetControlLayer(JNIEnv*, jclass, jlong tx, jlong control, jint z) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.layer = z; layer.relativeTo.reset(); });
}
void SetRelativeControlLayer(JNIEnv*, jclass, jlong tx, jlong control, jlong relative, jint z) {
    std::weak_ptr<SoftwareLayer> target;
    if (relative) target = Pointer<WindowBuffer>(relative)->layer;
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.layer = z; layer.relativeTo = target; });
}
void ReparentControl(JNIEnv*, jclass, jlong tx, jlong control, jlong parent) {
    std::weak_ptr<SoftwareLayer> target;
    if (parent) target = Pointer<WindowBuffer>(parent)->layer;
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.parent = target; });
}
void SetControlPosition(JNIEnv*, jclass, jlong tx, jlong control, jfloat x, jfloat y) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.x = x; layer.y = y; });
}
void SetControlMatrix(JNIEnv*, jclass, jlong tx, jlong control, jfloat a, jfloat b, jfloat c, jfloat d) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.matrix = {a, b, c, d}; });
}
void SetControlCrop(JNIEnv*, jclass, jlong tx, jlong control, jint l, jint t, jint r, jint b) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.crop = {l, t, r, b}; });
}
void SetControlSize(JNIEnv*, jclass, jlong tx, jlong control, jint width, jint height) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.width = width; layer.height = height; });
}
void SetControlAlpha(JNIEnv*, jclass, jlong tx, jlong control, jfloat alpha) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.alpha = alpha; });
}
void SetControlCornerRadius(JNIEnv*, jclass, jlong tx, jlong control, jfloat radius) {
    QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.cornerRadius = radius; });
}
void SetControlColor(JNIEnv* env, jclass, jlong tx, jlong control, jfloatArray color) {
    std::array<float, 3> rgb;
    if (!color || env->GetArrayLength(color) < 3) {
        Throw(env, "java/lang/IllegalArgumentException", "SurfaceControl color needs RGB values");
        return;
    }
    env->GetFloatArrayRegion(color, 0, 3, rgb.data());
    if (!env->ExceptionCheck()) QueueLayerOperation(tx, control, [=](SoftwareLayer& layer) { layer.color = rgb; });
}

using GuestColorFilter = std::shared_ptr<OH_Drawing_ColorFilter>;
using DrawingFilter = std::unique_ptr<OH_Drawing_Filter, decltype(&OH_Drawing_FilterDestroy)>;
void DeleteColorFilter(void* pointer) { delete static_cast<GuestColorFilter*>(pointer); }
jlong ColorFilterFinalizer(JNIEnv*, jclass) { return Address(&DeleteColorFilter); }
jlong CreateBlendColorFilter(JNIEnv* env, jclass, jint color, jint mode) {
    if (mode < BLEND_MODE_CLEAR || mode > BLEND_MODE_LUMINOSITY) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid color filter blend mode");
        return 0;
    }
    auto* filter = OH_Drawing_ColorFilterCreateBlendMode(uint32_t(color), static_cast<OH_Drawing_BlendMode>(mode));
    return filter ? Address(new GuestColorFilter(filter, OH_Drawing_ColorFilterDestroy)) : 0;
}
jlong SetPaintColorFilter(jlong ptr, jlong filter) {
    Pointer<SolidPaint>(ptr)->colorFilter = filter ? *Pointer<GuestColorFilter>(filter) : GuestColorFilter{};
    return filter;
}
DrawingFilter AttachColorFilter(OH_Drawing_Brush* brush, const GuestColorFilter& color) {
    DrawingFilter filter(color ? OH_Drawing_FilterCreate() : nullptr, OH_Drawing_FilterDestroy);
    if (filter) {
        OH_Drawing_FilterSetColorFilter(filter.get(), color.get());
        OH_Drawing_BrushSetFilter(brush, filter.get());
    }
    return filter;
}

jint SavePaintLayer(jlong handle, jfloat left, jfloat top, jfloat right, jfloat bottom,
                    const SolidPaint* paint, jint alpha)
{
    const jint count = CanvasSaveCount(handle);
    RectHandle bounds(OH_Drawing_RectCreate(left, top, right, bottom), OH_Drawing_RectDestroy);
    Brush brush(OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    DrawingFilter filter(nullptr, OH_Drawing_FilterDestroy);
    if (paint) {
        OH_Drawing_BrushSetBlendMode(brush.get(), static_cast<OH_Drawing_BlendMode>(paint->blendMode));
        filter = AttachColorFilter(brush.get(), paint->colorFilter);
    }
    OH_Drawing_BrushSetAlpha(brush.get(), static_cast<uint8_t>(std::clamp(alpha, 0, 255)));
    OH_Drawing_CanvasSaveLayer(CanvasTarget(handle), bounds.get(), brush.get());
    return count;
}

jint CanvasSaveLayerAlpha(jlong handle, jfloat left, jfloat top, jfloat right, jfloat bottom, jint alpha, jint)
{
    return SavePaintLayer(handle, left, top, right, bottom, nullptr, alpha);
}

jint CanvasSaveLayer(jlong handle, jfloat left, jfloat top, jfloat right, jfloat bottom, jlong ptr, jint)
{
    auto* paint = Pointer<SolidPaint>(ptr);
    return SavePaintLayer(handle, left, top, right, bottom, paint, paint ? paint->argb >> 24 : 255);
}

using GuestShader = std::shared_ptr<OH_Drawing_ShaderEffect>;
void DeleteShader(void* pointer) { delete static_cast<GuestShader*>(pointer); }
jlong ShaderFinalizer(JNIEnv*, jclass) { return Address(&DeleteShader); }
jlong CreateBitmapShader(JNIEnv* env, jclass, jlong matrix, jlong bitmap, jint tileX, jint tileY)
{
    if (tileX < 0 || tileX > 2 || tileY < 0 || tileY > 2) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid bitmap tile mode");
        return 0;
    }
    auto* pixels = GetGuestBitmapForDrawing(env, bitmap);
    if (!pixels) return 0;
    using Image = std::unique_ptr<OH_Drawing_Image, decltype(&OH_Drawing_ImageDestroy)>;
    using Sampling = std::unique_ptr<OH_Drawing_SamplingOptions, decltype(&OH_Drawing_SamplingOptionsDestroy)>;
    Image image(OH_Drawing_ImageCreate(), OH_Drawing_ImageDestroy);
    Sampling options(OH_Drawing_SamplingOptionsCreate(FILTER_MODE_LINEAR, MIPMAP_MODE_NONE),
                     OH_Drawing_SamplingOptionsDestroy);
    if (!image || !options || !OH_Drawing_ImageBuildFromBitmap(image.get(), pixels)) {
        Throw(env, "java/lang/IllegalStateException", "Cannot prepare bitmap shader image");
        return 0;
    }
    auto* effect = OH_Drawing_ShaderEffectCreateImageShader(image.get(),
        static_cast<OH_Drawing_TileMode>(tileX), static_cast<OH_Drawing_TileMode>(tileY),
        options.get(), Pointer<OH_Drawing_Matrix>(matrix));
    if (!effect) {
        Throw(env, "java/lang/IllegalArgumentException", "Cannot create bitmap shader");
        return 0;
    }
    return Address(new GuestShader(effect, OH_Drawing_ShaderEffectDestroy));
}

jlong CreateLinearGradient(JNIEnv* env, jobject, jlong matrix, jfloat x0, jfloat y0, jfloat x1, jfloat y1,
                           jlongArray colors, jfloatArray positions, jint tileMode, jlong) {
    const jint size = env->GetArrayLength(colors);
    if (size < 2 || (positions && env->GetArrayLength(positions) != size) || tileMode < 0 || tileMode > 3) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid linear gradient");
        return 0;
    }
    std::vector<jlong> packed(size);
    std::vector<uint32_t> argb(size);
    env->GetLongArrayRegion(colors, 0, size, packed.data());
    if (env->ExceptionCheck()) return 0;
    for (int i = 0; i < size; ++i) {
        if (uint32_t(packed[i]) != 0) {
            Throw(env, "java/lang/UnsupportedOperationException", "Guest linear gradients require sRGB colors");
            return 0;
        }
        argb[i] = uint64_t(packed[i]) >> 32;
    }
    std::vector<float> stops;
    if (positions) { stops.resize(size); env->GetFloatArrayRegion(positions, 0, size, stops.data()); }
    if (env->ExceptionCheck()) return 0;
    OH_Drawing_Point2D start{x0,y0}, end{x1,y1};
    auto* shader = OH_Drawing_ShaderEffectCreateLinearGradientWithLocalMatrix(&start, &end,
        argb.data(), positions ? stops.data() : nullptr, size, static_cast<OH_Drawing_TileMode>(tileMode),
        Pointer<OH_Drawing_Matrix>(matrix));
    if (!shader) { Throw(env, "java/lang/IllegalArgumentException", "Cannot create guest gradient"); return 0; }
    return Address(new GuestShader(shader, OH_Drawing_ShaderEffectDestroy));
}

std::mutex localeMutex;
std::unordered_map<std::string, jint> localeIds;

void DeletePaint(void* address) { delete static_cast<SolidPaint*>(address); }
jlong PaintFinalizer(JNIEnv*, jclass) { return Address(&DeletePaint); }
jlong InitPaint(JNIEnv*, jclass) { return Address(new SolidPaint()); }
jlong CopyPaint(JNIEnv*, jclass, jlong source) { return Address(new SolidPaint(*Pointer<SolidPaint>(source))); }

// ART omits JNIEnv and jclass for Paint's @CriticalNative primitive methods.
void ResetPaint(jlong ptr) { *Pointer<SolidPaint>(ptr) = {}; }
void SetPaint(jlong dest, jlong source) { *Pointer<SolidPaint>(dest) = *Pointer<SolidPaint>(source); }
void SetPaintFlags(jlong ptr, jint flags) { Pointer<SolidPaint>(ptr)->flags = flags; }
jint GetPaintFlags(jlong ptr) { return Pointer<SolidPaint>(ptr)->flags; }
jint GetPaintHinting(jlong ptr) { return Pointer<SolidPaint>(ptr)->hinting; }
void SetPaintHinting(jlong ptr, jint hinting) { Pointer<SolidPaint>(ptr)->hinting = hinting ? 1 : 0; }
void SetPaintColor(jlong ptr, jint color) { Pointer<SolidPaint>(ptr)->argb = color; }
void SetPaintShadowLayer(jlong ptr, jfloat radius, jfloat dx, jfloat dy, jlong, jlong color) {
    auto& shadow = Pointer<SolidPaint>(ptr)->shadow;
    shadow.reset();
    if (!(radius > 0)) return;
    if (static_cast<uint32_t>(color) != 0) {
        std::fprintf(stderr, "Guest Paint shadow requires sRGB color\n");
        return;
    }
    auto* layer = OH_Drawing_ShadowLayerCreate(radius, dx, dy, static_cast<uint64_t>(color) >> 32);
    if (layer) shadow = std::shared_ptr<OH_Drawing_ShadowLayer>(layer, OH_Drawing_ShadowLayerDestroy);
}
jboolean HasPaintShadowLayer(jlong ptr) { return Pointer<SolidPaint>(ptr)->shadow != nullptr; }
// Java owns one handle. Copied Paint objects retain their own shared reference.
using GuestPathEffect = std::shared_ptr<OH_Drawing_PathEffect>;
jlong StorePathEffect(OH_Drawing_PathEffect* effect)
{
    return effect ? Address(new GuestPathEffect(effect, OH_Drawing_PathEffectDestroy)) : 0;
}
void DeletePathEffect(JNIEnv*, jclass, jlong handle) { delete Pointer<GuestPathEffect>(handle); }
jlong SetPaintPathEffect(jlong paint, jlong handle)
{
    Pointer<SolidPaint>(paint)->pathEffect = handle ? *Pointer<GuestPathEffect>(handle) : GuestPathEffect{};
    return handle;
}
jlong CreateDashEffect(JNIEnv* env, jclass, jfloatArray intervals, jfloat phase)
{
    if (!intervals || !std::isfinite(phase)) return 0;
    const jsize count = env->GetArrayLength(intervals) & ~1;
    if (count < 2) return 0;
    std::vector<float> pattern(count);
    env->GetFloatArrayRegion(intervals, 0, count, pattern.data());
    if (env->ExceptionCheck()) return 0;
    float period = 0;
    for (float step : pattern) {
        if (step < 0) return 0;
        period += step;
    }
    if (!(period > 0) || !std::isfinite(period)) return 0;
    return StorePathEffect(OH_Drawing_CreateDashPathEffect(pattern.data(), count, phase));
}
jlong CreateCornerEffect(JNIEnv*, jclass, jfloat radius)
{
    return radius > 0 ? StorePathEffect(OH_Drawing_CreateCornerPathEffect(radius)) : 0;
}
jlong CreateDiscreteEffect(JNIEnv*, jclass, jfloat length, jfloat deviation)
{
    return length > 0 ? StorePathEffect(OH_Drawing_CreateDiscretePathEffect(length, deviation)) : 0;
}
jlong CreateShapeDashEffect(JNIEnv*, jclass, jlong path, jfloat advance, jfloat phase, jint style)
{
    if (!path || !(advance > 0) || style < 0 || style > 2) return 0;
    return StorePathEffect(OH_Drawing_CreatePathDashEffect(GetGuestPathForDrawing(path), advance, phase,
        static_cast<OH_Drawing_PathDashStyle>(style)));
}
template<auto Combine>
jlong CombinePathEffects(JNIEnv*, jclass, jlong first, jlong second)
{
    if (!first || !second) return 0;
    return StorePathEffect(Combine(Pointer<GuestPathEffect>(first)->get(), Pointer<GuestPathEffect>(second)->get()));
}

jlong SetPaintShader(jlong ptr, jlong shader) {
    Pointer<SolidPaint>(ptr)->shader = shader ? *Pointer<GuestShader>(shader) : GuestShader{};
    return shader;
}
void SetPaintBlendMode(jlong ptr, jint mode) { Pointer<SolidPaint>(ptr)->blendMode = mode; }
jfloat GetTextSize(jlong ptr) { return Pointer<SolidPaint>(ptr)->textSize; }
void SetTextSize(jlong ptr, jfloat size) { Pointer<SolidPaint>(ptr)->textSize = size; }
jfloat GetTextScaleX(jlong ptr) { return Pointer<SolidPaint>(ptr)->textScaleX; }
void SetTextScaleX(jlong ptr, jfloat scale) { Pointer<SolidPaint>(ptr)->textScaleX = scale; }
jfloat GetTextSkewX(jlong ptr) { return Pointer<SolidPaint>(ptr)->textSkewX; }
void SetTextSkewX(jlong ptr, jfloat skew) { Pointer<SolidPaint>(ptr)->textSkewX = skew; }
void SetTypeface(jlong ptr, jlong typeface) { Pointer<SolidPaint>(ptr)->typeface = GetGuestTypeface(typeface); }
void SetElegantTextHeight(jlong ptr, jboolean value) { Pointer<SolidPaint>(ptr)->elegantTextHeight = value; }
jboolean IsElegantTextHeight(jlong ptr) { return Pointer<SolidPaint>(ptr)->elegantTextHeight; }
jint GetStyle(jlong ptr) { return Pointer<SolidPaint>(ptr)->textStyle; }
void SetStyle(jlong ptr, jint style) { Pointer<SolidPaint>(ptr)->textStyle = style; }
jfloat GetStrokeMiter(jlong ptr) { return Pointer<SolidPaint>(ptr)->strokeMiter; }
void SetStrokeMiter(jlong ptr, jfloat miter) {
    if (miter >= 0) Pointer<SolidPaint>(ptr)->strokeMiter = miter;
}
jint GetStrokeCap(jlong ptr) { return Pointer<SolidPaint>(ptr)->strokeCap; }
void SetStrokeCap(jlong ptr, jint cap) { Pointer<SolidPaint>(ptr)->strokeCap = cap; }
jint GetStrokeJoin(jlong ptr) { return Pointer<SolidPaint>(ptr)->strokeJoin; }
void SetStrokeJoin(jlong ptr, jint join) { Pointer<SolidPaint>(ptr)->strokeJoin = join; }
jfloat GetStrokeWidth(jlong ptr) { return Pointer<SolidPaint>(ptr)->strokeWidth; }
void SetStrokeWidth(jlong ptr, jfloat width) { Pointer<SolidPaint>(ptr)->strokeWidth = width; }
jint GetTextAlign(jlong ptr) { return Pointer<SolidPaint>(ptr)->textAlign; }
void SetTextAlign(jlong ptr, jint align) { Pointer<SolidPaint>(ptr)->textAlign = align; }
jfloat GetLetterSpacing(jlong ptr) { return Pointer<SolidPaint>(ptr)->letterSpacing; }
void SetLetterSpacing(jlong ptr, jfloat spacing) { Pointer<SolidPaint>(ptr)->letterSpacing = spacing; }
jfloat GetWordSpacing(jlong ptr) { return Pointer<SolidPaint>(ptr)->wordSpacing; }
void SetWordSpacing(jlong ptr, jfloat spacing) { Pointer<SolidPaint>(ptr)->wordSpacing = spacing; }
jint GetStartHyphen(jlong ptr) { return Pointer<SolidPaint>(ptr)->startHyphen; }
jint GetEndHyphen(jlong ptr) { return Pointer<SolidPaint>(ptr)->endHyphen; }
void SetStartHyphen(jlong ptr, jint value) { Pointer<SolidPaint>(ptr)->startHyphen = value; }
void SetEndHyphen(jlong ptr, jint value) { Pointer<SolidPaint>(ptr)->endHyphen = value; }
jboolean EqualsTextMeasurement(jlong left, jlong right) {
    const auto& a = *Pointer<SolidPaint>(left);
    const auto& b = *Pointer<SolidPaint>(right);
    return a.typeface == b.typeface && a.textSize == b.textSize && a.textScaleX == b.textScaleX
        && a.textSkewX == b.textSkewX && a.letterSpacing == b.letterSpacing && a.wordSpacing == b.wordSpacing
        && a.flags == b.flags && a.localeId == b.localeId && a.startHyphen == b.startHyphen && a.endHyphen == b.endHyphen
        && a.elegantTextHeight == b.elegantTextHeight && a.hinting == b.hinting;
}
jfloat TextAscent(jlong ptr) { return GuestFontMetrics(*Pointer<SolidPaint>(ptr)).ascent; }
jfloat TextDescent(jlong ptr) { return GuestFontMetrics(*Pointer<SolidPaint>(ptr)).descent; }

jfloat FontMetrics(JNIEnv* env, jclass, jlong ptr, jobject result) {
    auto m = GuestFontMetrics(*Pointer<SolidPaint>(ptr));
    if (result) {
        jclass type = env->GetObjectClass(result);
        const char* names[] = {"top", "ascent", "descent", "bottom", "leading"};
        const float values[] = {m.top, m.ascent, m.descent, m.bottom, m.leading};
        for (unsigned i = 0; i < 5; ++i) {
            jfieldID field = env->GetFieldID(type, names[i], "F");
            if (!field) break;
            env->SetFloatField(result, field, values[i]);
        }
        env->DeleteLocalRef(type);
    }
    return m.descent - m.ascent + m.leading;
}
jint FontMetricsInt(JNIEnv* env, jclass, jlong ptr, jobject result) {
    auto m = GuestFontMetrics(*Pointer<SolidPaint>(ptr));
    const char* names[] = {"top", "ascent", "descent", "bottom", "leading"};
    const jint values[] = {jint(std::floor(m.top)), jint(std::round(m.ascent)), jint(std::round(m.descent)),
                           jint(std::ceil(m.bottom)), jint(std::round(m.leading))};
    if (result) {
        jclass type = env->GetObjectClass(result);
        for (unsigned i = 0; i < 5; ++i) {
            jfieldID field = env->GetFieldID(type, names[i], "I");
            if (!field) break;
            env->SetIntField(result, field, values[i]);
        }
        env->DeleteLocalRef(type);
    }
    return values[2] - values[1] + values[4];
}

std::u16string TextSlice(JNIEnv* env, jstring text, jint start, jint count) {
    std::u16string out(count, 0);
    if (count) env->GetStringRegion(text, start, count, reinterpret_cast<jchar*>(out.data()));
    return out;
}
std::u16string TextSlice(JNIEnv* env, jcharArray text, jint start, jint count) {
    std::u16string out(count, 0);
    if (count) env->GetCharArrayRegion(text, start, count, reinterpret_cast<jchar*>(out.data()));
    return out;
}
template<typename Text> void TextBounds(JNIEnv* env, jlong ptr, Text input, jint start, jint count, jobject result) {
    auto text = TextSlice(env, input, start, count);
    if (env->ExceptionCheck()) return;
    auto bounds = GuestGlyphBounds(*Pointer<SolidPaint>(ptr), text);
    jclass type = env->GetObjectClass(result);
    env->CallVoidMethod(result, env->GetMethodID(type, "set", "(IIII)V"),
        jint(std::floor(bounds.left)), jint(std::floor(bounds.top)),
        jint(std::ceil(bounds.right)), jint(std::ceil(bounds.bottom)));
    env->DeleteLocalRef(type);
}
void TextBoundsString(JNIEnv* env, jclass, jlong ptr, jstring text, jint start, jint end, jint, jobject rect) {
    TextBounds(env, ptr, text, start, end-start, rect);
}
void TextBoundsArray(JNIEnv* env, jclass, jlong ptr, jcharArray text, jint start, jint count, jint, jobject rect) {
    TextBounds(env, ptr, text, start, count, rect);
}
float UnderlinePosition(jlong paint) { return GuestFontMetrics(*Pointer<SolidPaint>(paint)).underlinePosition; }
float UnderlineThickness(jlong paint) { return GuestFontMetrics(*Pointer<SolidPaint>(paint)).underlineThickness; }
float StrikePosition(jlong paint) { return GuestFontMetrics(*Pointer<SolidPaint>(paint)).strikeoutPosition; }
float StrikeThickness(jlong paint) { return GuestFontMetrics(*Pointer<SolidPaint>(paint)).strikeoutThickness; }
template<typename Text> jfloat TextAdvances(JNIEnv* env, jlong ptr, Text input, jint start, jint count,
                                            jfloatArray advances, jint advanceOffset) {
    auto text = TextSlice(env, input, start, count);
    if (env->ExceptionCheck()) return 0;
    std::vector<float> widths;
    float value = GuestTextAdvances(*Pointer<SolidPaint>(ptr), text, advances ? &widths : nullptr);
    if (advances && count) env->SetFloatArrayRegion(advances, advanceOffset, count, widths.data());
    return value;
}
jfloat TextAdvancesString(JNIEnv* env, jclass, jlong ptr, jstring text, jint start, jint end,
                          jint, jint, jint, jfloatArray advances, jint offset) {
    return TextAdvances(env, ptr, text, start, end-start, advances, offset);
}
jfloat TextAdvancesArray(JNIEnv* env, jclass, jlong ptr, jcharArray text, jint start, jint count,
                         jint, jint, jint, jfloatArray advances, jint offset) {
    return TextAdvances(env, ptr, text, start, count, advances, offset);
}
// Android cursor offsets are UTF-16 indices. ICU character boundaries keep
// combining marks, surrogate pairs and emoji sequences together in either direction.
template<typename Text>
jint TextRunCursor(JNIEnv* env, jclass, jlong, Text text, jint start, jint count,
                   jint /*direction*/, jint offset, jint option)
{
    if (start < 0 || count < 0 || offset < start || offset - start > count || option < 0 || option > 4) {
        Throw(env, "java/lang/IndexOutOfBoundsException", "Invalid cursor context");
        return -1;
    }
    auto context = TextSlice(env, text, start, count);
    if (env->ExceptionCheck()) return -1;
    jclass type = env->FindClass("android/icu/text/BreakIterator");
    if (!type) return -1;
    jmethodID create = env->GetStaticMethodID(type, "getCharacterInstance", "()Landroid/icu/text/BreakIterator;");
    if (!create) return -1;
    jobject iterator = env->CallStaticObjectMethod(type, create);
    if (!iterator || env->ExceptionCheck()) return -1;
    jstring value = env->NewString(reinterpret_cast<const jchar*>(context.data()), count);
    if (!value) return -1;
    jmethodID setText = env->GetMethodID(type, "setText", "(Ljava/lang/String;)V");
    if (!setText) return -1;
    env->CallVoidMethod(iterator, setText, value);
    if (env->ExceptionCheck()) return -1;
    const jint index = offset - start;
    // AFTER, AT_OR_AFTER, BEFORE, AT_OR_BEFORE, AT.
    if (option == 1 || option == 3 || option == 4) {
        jmethodID boundary = env->GetMethodID(type, "isBoundary", "(I)Z");
        if (!boundary) return -1;
        if (env->CallBooleanMethod(iterator, boundary, index)) return offset;
        if (env->ExceptionCheck() || option == 4) return -1;
    }
    const bool forward = option < 2;
    jmethodID move = env->GetMethodID(type, forward ? "following" : "preceding", "(I)I");
    if (!move) return -1;
    const jint next = env->CallIntMethod(iterator, move, index);
    if (env->ExceptionCheck()) return -1;
    return start + (next < 0 ? (forward ? count : 0) : next);
}

jfloat TextRunAdvance(JNIEnv* env, jclass, jlong ptr, jcharArray text, jint start, jint end,
                      jint, jint, jboolean, jint offset) {
    if (offset < start || offset > end) { Throw(env, "java/lang/IndexOutOfBoundsException", "Invalid text run offset"); return 0; }
    return TextAdvances(env, ptr, text, start, offset-start, nullptr, 0);
}
jint TextOffsetForAdvance(JNIEnv* env, jclass, jlong ptr, jcharArray text, jint start, jint end,
                         jint, jint, jboolean, jfloat desired) {
    auto value = TextSlice(env, text, start, end-start);
    if (env->ExceptionCheck()) return start;
    std::vector<float> advances;
    GuestTextAdvances(*Pointer<SolidPaint>(ptr), value, &advances);
    float width = 0;
    for (size_t i = 0; i < advances.size(); ++i) {
        if (desired < width + advances[i] * .5f) return start + jint(i);
        width += advances[i];
    }
    return end;
}
jboolean TextHasGlyph(JNIEnv* env, jclass, jlong ptr, jint, jstring input) {
    if (!input) return false;
    auto text = TextSlice(env, input, 0, env->GetStringLength(input));
    return !env->ExceptionCheck() && GuestTextHasGlyph(*Pointer<SolidPaint>(ptr), text);
}
template<typename Text> void DrawTextSlice(JNIEnv* env, jlong canvas, Text input, jint start, jint count,
                                         jfloat x, jfloat y, bool rtl, jlong paint) {
    auto target = FindCanvas(env, canvas);
    if (!target) return;
    auto text = TextSlice(env, input, start, count);
    if (env->ExceptionCheck()) return;
    GuestTextStyle style = *Pointer<SolidPaint>(paint);
    style.flags = target->drawFilter.apply(style.flags);
    GuestDrawText(target->canvas.get(), style, text, x, y, rtl);
}
void DrawTextString(JNIEnv* env, jclass, jlong canvas, jstring text, jint start, jint end,
                    jfloat x, jfloat y, jint flags, jlong paint) {
    DrawTextSlice(env, canvas, text, start, end-start, x, y, (flags & 1) != 0, paint);
}
void DrawTextArray(JNIEnv* env, jclass, jlong canvas, jcharArray text, jint start, jint count,
                   jfloat x, jfloat y, jint flags, jlong paint) {
    DrawTextSlice(env, canvas, text, start, count, x, y, (flags & 1) != 0, paint);
}
void DrawTextRunString(JNIEnv* env, jclass, jlong canvas, jstring text, jint start, jint end,
                       jint, jint, jfloat x, jfloat y, jboolean rtl, jlong paint) {
    DrawTextSlice(env, canvas, text, start, end-start, x, y, rtl, paint);
}
void DrawTextRunArray(JNIEnv* env, jclass, jlong canvas, jcharArray text, jint start, jint count,
                      jint, jint, jfloat x, jfloat y, jboolean rtl, jlong paint, jlong) {
    DrawTextSlice(env, canvas, text, start, count, x, y, rtl, paint);
}
void SetPaintAlpha(jlong ptr, jint alpha)
{
    auto& argb = Pointer<SolidPaint>(ptr)->argb;
    argb = (argb & 0x00ffffffu) | (static_cast<uint32_t>(std::clamp(alpha, 0, 255)) << 24);
}
template <jint Mask>
void SetPaintFlag(jlong ptr, jboolean enabled)
{
    auto& flags = Pointer<SolidPaint>(ptr)->flags;
    flags = enabled ? flags | Mask : flags & ~Mask;
}
void SetPaintLocale(jlong ptr, jint localeId) { Pointer<SolidPaint>(ptr)->localeId = localeId; }
jint InternPaintLocale(JNIEnv* env, jclass, jlong ptr, jstring localeTags)
{
    const char* text = env->GetStringUTFChars(localeTags, nullptr);
    if (!text) return 0;
    std::string tags(text);
    env->ReleaseStringUTFChars(localeTags, text);
    std::lock_guard<std::mutex> lock(localeMutex);
    const jint id = localeIds.try_emplace(std::move(tags), localeIds.size() + 1).first->second;
    SetPaintLocale(ptr, id);
    return id;
}

template<typename Draw>
void DrawPaintedShape(JNIEnv* env, jlong canvasPtr, jlong paintPtr, Draw draw, bool strokeOnly = false)
{
    auto target = FindCanvas(env, canvasPtr);
    if (!target) return;
    const auto* paint = Pointer<SolidPaint>(paintPtr);
    auto* canvas = target->canvas.get();
    Brush brush(OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    OH_Drawing_BrushSetColor(brush.get(), paint->argb);
    const bool antiAlias = (target->drawFilter.apply(paint->flags) & 1) != 0;
    OH_Drawing_BrushSetAntiAlias(brush.get(), antiAlias);
    OH_Drawing_BrushSetBlendMode(brush.get(), static_cast<OH_Drawing_BlendMode>(paint->blendMode));
    if (paint->shader) {
        OH_Drawing_BrushSetShaderEffect(brush.get(), paint->shader.get());
        OH_Drawing_BrushSetAlpha(brush.get(), paint->argb >> 24);
    }
    auto filter = AttachColorFilter(brush.get(), paint->colorFilter);
    const bool fill = !strokeOnly && paint->textStyle != 1;
    const bool stroke = strokeOnly || paint->textStyle != 0;
    Pen pen(stroke ? OH_Drawing_PenCreate() : nullptr, OH_Drawing_PenDestroy);
    if (fill) OH_Drawing_CanvasAttachBrush(canvas, brush.get());
    if (stroke) {
        OH_Drawing_PenSetColor(pen.get(), paint->argb);
        OH_Drawing_PenSetWidth(pen.get(), paint->strokeWidth);
        OH_Drawing_PenSetMiterLimit(pen.get(), paint->strokeMiter);
        OH_Drawing_PenSetCap(pen.get(), static_cast<OH_Drawing_PenLineCapStyle>(paint->strokeCap));
        OH_Drawing_PenSetJoin(pen.get(), static_cast<OH_Drawing_PenLineJoinStyle>(paint->strokeJoin));
        OH_Drawing_PenSetAntiAlias(pen.get(), antiAlias);
        OH_Drawing_PenSetBlendMode(pen.get(), static_cast<OH_Drawing_BlendMode>(paint->blendMode));
        if (filter) OH_Drawing_PenSetFilter(pen.get(), filter.get());
        if (paint->pathEffect) OH_Drawing_PenSetPathEffect(pen.get(), paint->pathEffect.get());
        if (paint->shader) {
            OH_Drawing_PenSetShaderEffect(pen.get(), paint->shader.get());
            OH_Drawing_PenSetAlpha(pen.get(), paint->argb >> 24);
        }
        OH_Drawing_CanvasAttachPen(canvas, pen.get());
    }
    draw(canvas);
    if (stroke) OH_Drawing_CanvasDetachPen(canvas);
    if (fill) OH_Drawing_CanvasDetachBrush(canvas);
}

void DrawGuestLine(JNIEnv* env, jclass, jlong canvasPtr, jfloat x0, jfloat y0, jfloat x1, jfloat y1, jlong paintPtr)
{
    // Android Canvas.drawLine always strokes, regardless of Paint.Style.
    DrawPaintedShape(env, canvasPtr, paintPtr, [=](OH_Drawing_Canvas* canvas) {
        OH_Drawing_CanvasDrawLine(canvas, x0, y0, x1, y1);
    }, true);
}

void DrawGuestPath(JNIEnv* env, jclass, jlong canvasPtr, jlong path, jlong paintPtr)
{
    DrawPaintedShape(env, canvasPtr, paintPtr, [=](OH_Drawing_Canvas* canvas) {
        OH_Drawing_CanvasDrawPath(canvas, GetGuestPathForDrawing(path));
    });
}

void DrawSolidRoundRect(JNIEnv* env, jclass, jlong canvasPtr, jfloat left, jfloat top, jfloat right,
                        jfloat bottom, jfloat rx, jfloat ry, jlong paintPtr)
{
    if (!(right > left && bottom > top)) return;
    DrawPaintedShape(env, canvasPtr, paintPtr, [=](OH_Drawing_Canvas* canvas) {
        std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)> rect(
            OH_Drawing_RectCreate(left, top, right, bottom), OH_Drawing_RectDestroy);
        if (rx > 0 && ry > 0) {
            std::unique_ptr<OH_Drawing_RoundRect, decltype(&OH_Drawing_RoundRectDestroy)> round(
                OH_Drawing_RoundRectCreate(rect.get(), rx, ry), OH_Drawing_RoundRectDestroy);
            OH_Drawing_CanvasDrawRoundRect(canvas, round.get());
        } else {
            OH_Drawing_CanvasDrawRect(canvas, rect.get());
        }
    });
}

void DrawSolidRect(JNIEnv* env, jclass type, jlong canvasPtr, jfloat left, jfloat top, jfloat right,
                   jfloat bottom, jlong paintPtr)
{
    DrawSolidRoundRect(env, type, canvasPtr, left, top, right, bottom, 0, 0, paintPtr);
}

void DrawOval(JNIEnv* env, jclass type, jlong canvasPtr, jfloat left, jfloat top, jfloat right,
              jfloat bottom, jlong paintPtr)
{
    DrawSolidRoundRect(env, type, canvasPtr, left, top, right, bottom,
                       (right - left) * 0.5f, (bottom - top) * 0.5f, paintPtr);
}

void DrawCircle(JNIEnv* env, jclass type, jlong canvasPtr, jfloat x, jfloat y, jfloat radius, jlong paintPtr)
{
    DrawSolidRoundRect(env, type, canvasPtr, x - radius, y - radius, x + radius, y + radius,
                       radius, radius, paintPtr);
}

void DrawBitmapRect(JNIEnv* env, jclass, jlong canvasPtr, jlong bitmapPtr,
                    jfloat srcLeft, jfloat srcTop, jfloat srcRight, jfloat srcBottom,
                    jfloat dstLeft, jfloat dstTop, jfloat dstRight, jfloat dstBottom,
                    jlong paintPtr, jint screenDensity, jint bitmapDensity)
{
    auto target = FindCanvas(env, canvasPtr);
    if (!target) return;
    auto* bitmap = GetGuestBitmapForDrawing(env, bitmapPtr);
    if (!bitmap) return;
    if (!(srcRight > srcLeft && srcBottom > srcTop && dstRight > dstLeft && dstBottom > dstTop)) return;
    auto* canvas = target->canvas.get();
    using Rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>;
    Rect src(OH_Drawing_RectCreate(srcLeft, srcTop, srcRight, srcBottom), OH_Drawing_RectDestroy);
    Rect dst(OH_Drawing_RectCreate(dstLeft, dstTop, dstRight, dstBottom), OH_Drawing_RectDestroy);
    const auto* paint = Pointer<SolidPaint>(paintPtr);
    jint flags = paint ? paint->flags : 0;
    if (screenDensity && screenDensity != bitmapDensity) flags |= 2;
    const bool filter = (target->drawFilter.apply(flags) & 2) != 0;
    using Sampling = std::unique_ptr<OH_Drawing_SamplingOptions, decltype(&OH_Drawing_SamplingOptionsDestroy)>;
    Sampling options(OH_Drawing_SamplingOptionsCreate(filter ? FILTER_MODE_LINEAR : FILTER_MODE_NEAREST,
                                                      MIPMAP_MODE_NONE), OH_Drawing_SamplingOptionsDestroy);
    const uint32_t alpha = paint ? paint->argb >> 24 : 255u;
    if (!alpha) return;
    const bool layer = alpha < 255u || (paint && paint->colorFilter);
    Brush opacity(layer ? OH_Drawing_BrushCreate() : nullptr, OH_Drawing_BrushDestroy);
    DrawingFilter colorFilter(nullptr, OH_Drawing_FilterDestroy);
    if (layer) {
        OH_Drawing_BrushSetAlpha(opacity.get(), static_cast<uint8_t>(alpha));
        if (paint) colorFilter = AttachColorFilter(opacity.get(), paint->colorFilter);
        OH_Drawing_CanvasSaveLayer(canvas, dst.get(), opacity.get());
    }
    OH_Drawing_CanvasDrawBitmapRect(canvas, bitmap, src.get(), dst.get(), options.get());
    if (layer) OH_Drawing_CanvasRestore(canvas);
}

void DrawBitmapAt(JNIEnv* env, jclass cls, jlong canvasPtr, jlong bitmapPtr,
                  jfloat left, jfloat top, jlong paintPtr, jint canvasDensity,
                  jint screenDensity, jint bitmapDensity)
{
    auto* bitmap = GetGuestBitmapForDrawing(env, bitmapPtr);
    if (!bitmap) return;
    const jfloat width = OH_Drawing_BitmapGetWidth(bitmap);
    const jfloat height = OH_Drawing_BitmapGetHeight(bitmap);
    const jfloat scale = canvasDensity && bitmapDensity ? jfloat(canvasDensity) / bitmapDensity : 1.f;
    DrawBitmapRect(env, cls, canvasPtr, bitmapPtr, 0, 0, width, height,
                   left, top, left + width * scale, top + height * scale, paintPtr, screenDensity, bitmapDensity);
}

void DrawBitmapMatrix(JNIEnv* env, jclass cls, jlong canvasPtr, jlong bitmapPtr,
                      jlong matrixPtr, jlong paintPtr)
{
    auto target = FindCanvas(env, canvasPtr);
    if (!target) return;
    auto* canvas = target->canvas.get();
    OH_Drawing_CanvasSave(canvas);
    CanvasConcat(canvasPtr, matrixPtr);
    // The supplied matrix defines the entire bitmap transform, including scale.
    DrawBitmapAt(env, cls, canvasPtr, bitmapPtr, 0, 0, paintPtr, 0, 0, 0);
    OH_Drawing_CanvasRestore(canvas);
}

struct NinePatchData { std::vector<int> x,y; };
std::unique_ptr<NinePatchData> ParsePatch(JNIEnv* env,jbyteArray bytes) {
    if (!bytes || env->GetArrayLength(bytes)<32) return nullptr;
    std::vector<uint8_t> data(env->GetArrayLength(bytes));
    env->GetByteArrayRegion(bytes,0,data.size(),reinterpret_cast<jbyte*>(data.data()));
    const unsigned nx=data[1],ny=data[2],nc=data[3];
    if (!data[0] || !nx || !ny || nx%2 || ny%2 || data.size()<32+4*(nx+ny+nc)) return nullptr;
    auto patch=std::make_unique<NinePatchData>();
    for (unsigned i=0;i<nx+ny;i++) {
        int value;std::memcpy(&value,data.data()+32+4*i,4);
        auto& axis=i<nx?patch->x:patch->y;
        if(value<0 || (!axis.empty() && value<axis.back()))return nullptr;
        axis.push_back(value);
    }
    return patch;
}
jboolean IsPatch(JNIEnv* env,jclass,jbyteArray bytes) { return bool(ParsePatch(env,bytes)); }
jlong ValidatePatch(JNIEnv* env,jclass,jbyteArray bytes) {
    auto patch=ParsePatch(env,bytes);
    if (!patch) { Throw(env,"java/lang/IllegalArgumentException","Invalid nine-patch stretch data");return 0; }
    std::printf("CLOUD: NINE_PATCH_VALIDATED x=%zu y=%zu\n",patch->x.size(),patch->y.size());
    return Address(patch.release());
}
void DeletePatch(JNIEnv*,jclass,jlong handle) { delete Pointer<NinePatchData>(handle); }
jlong PatchTransparentRegion(JNIEnv*,jclass,jlong,jlong,jobject) { return 0; }
struct PatchAxis { float from,to,destFrom,destTo; };
std::vector<PatchAxis> LayoutPatch(const std::vector<int>& divs,float source,float start,float end,float density) {
    std::vector<PatchAxis> segments;
    if(divs.empty() || divs.back()>source || end<=start)return segments;
    float stretch=0;
    for(size_t i=0;i<divs.size();i+=2)stretch+=divs[i+1]-divs[i];
    const float fixed=source-stretch, length=end-start;
    const float fixedScale=fixed>0?std::min(density,length/fixed):density;
    const float stretchScale=stretch>0?std::max(0.f,length-fixed*fixedScale)/stretch:0;
    float from=0,dest=start;
    for(size_t i=0;i<=divs.size();i++) {
        const float to=i<divs.size()?divs[i]:source;
        const float destTo=dest+(to-from)*(i%2?stretchScale:fixedScale);
        if(to>from && destTo>dest)segments.push_back({from,to,dest,destTo});
        from=to;dest=destTo;
    }
    return segments;
}
void DrawNinePatch(JNIEnv* env,jclass type,jlong canvas,jlong bitmap,jlong patchHandle,jfloat left,jfloat top,jfloat right,jfloat bottom,jlong paint,jint canvasDpi,jint bitmapDpi) {
    auto* pixels=GetGuestBitmapForDrawing(env,bitmap);const auto* patch=Pointer<NinePatchData>(patchHandle);
    if(!pixels || !patch)return;
    const float density=canvasDpi>0 && bitmapDpi>0?float(canvasDpi)/bitmapDpi:1.f;
    const auto xs=LayoutPatch(patch->x,OH_Drawing_BitmapGetWidth(pixels),left,right,density);
    const auto ys=LayoutPatch(patch->y,OH_Drawing_BitmapGetHeight(pixels),top,bottom,density);
    for(const auto& x:xs)for(const auto& y:ys)DrawBitmapRect(env,type,canvas,bitmap,x.from,y.from,x.to,y.to,x.destFrom,y.destFrom,x.destTo,y.destTo,paint,canvasDpi,bitmapDpi);
}

jint DrawVector(JNIEnv* env, jclass, jlong ptr, jlong canvasPtr, jlong colorFilter,
                jobject bounds, jboolean mirror, jboolean)
{
    auto* tree = Pointer<VectorTree>(ptr);
    auto target = FindCanvas(env, canvasPtr);
    if (!target) return 0;
    auto* canvas = target->canvas.get();
    const float left = env->GetIntField(bounds, rectLeft);
    const float top = env->GetIntField(bounds, rectTop);
    const float width = env->GetIntField(bounds, rectRight) - left;
    const float height = env->GetIntField(bounds, rectBottom) - top;
    if (width <= 0 || height <= 0 || tree->width <= 0 || tree->height <= 0) return 0;
    OH_Drawing_CanvasSave(canvas);
    using Rect = std::unique_ptr<OH_Drawing_Rect, decltype(&OH_Drawing_RectDestroy)>;
    Rect clip(OH_Drawing_RectCreate(left, top, left + width, top + height), OH_Drawing_RectDestroy);
    OH_Drawing_CanvasClipRect(canvas, clip.get(), INTERSECT, false);
    const bool layer = tree->alpha < 1.f || colorFilter;
    Brush opacity(layer ? OH_Drawing_BrushCreate() : nullptr, OH_Drawing_BrushDestroy);
    DrawingFilter filter(nullptr, OH_Drawing_FilterDestroy);
    if (layer) {
        OH_Drawing_BrushSetAlpha(opacity.get(), AlphaByte(tree->alpha));
        if (colorFilter) filter = AttachColorFilter(opacity.get(), *Pointer<GuestColorFilter>(colorFilter));
        OH_Drawing_CanvasSaveLayer(canvas, clip.get(), opacity.get());
    }
    OH_Drawing_CanvasTranslate(canvas, left + (mirror ? width : 0), top);
    OH_Drawing_CanvasScale(canvas, (mirror ? -width : width) / tree->width, height / tree->height);
    tree->root->Draw(canvas, tree->antialias);
    if (layer) OH_Drawing_CanvasRestore(canvas);
    OH_Drawing_CanvasRestore(canvas);
    // Android's return value accounts for a cached bitmap. The guest draws directly into Canvas.
    return 0;
}

jlong EmptyPathData(JNIEnv*, jclass) { return Address(new Path(NewPath())); }
jlong NewPathData(JNIEnv* env, jclass, jstring commands, jint)
{
    auto path = ParsePath(env, commands);
    return path ? Address(new Path(std::move(path))) : 0;
}
jlong CopyPathData(JNIEnv*, jclass, jlong ptr)
{
    auto& path = *Pointer<Path>(ptr);
    return Address(new Path(OH_Drawing_PathCopy(path.get()), OH_Drawing_PathDestroy));
}
void DeletePathData(JNIEnv*, jclass, jlong ptr) { delete Pointer<Path>(ptr); }
void SetPathData(JNIEnv*, jclass, jlong dest, jlong src)
{
    auto& path = *Pointer<Path>(src);
    Pointer<Path>(dest)->reset(OH_Drawing_PathCopy(path.get()));
}
void SetVectorPathData(JNIEnv*, jclass, jlong dest, jlong src)
{
    Pointer<PathNode>(dest)->outline.reset(OH_Drawing_PathCopy(Pointer<Path>(src)->get()));
}

#define METHOD(name, signature, fn) {name, signature, reinterpret_cast<void*>(fn)}
template <size_t N>
bool Register(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[N])
{
    jclass type = env->FindClass(name);
    if (!type) return false;
    const bool ok = env->RegisterNatives(type, methods, N) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}
}  // namespace

// Feed only an offline test pattern from the framework child. Leave the
// consumer alive until the posted frame has been acquired and released.
// Offline 8x4 fixture: opaque resize background, cropped SurfaceView,
// an Android tool pixel and a separate modal ViewRoot. No session or game frames.
bool AuditVideoOverlay() {
    constexpr int width = 8, height = 4;
    auto makeBitmap = [] {
        auto bitmap = std::shared_ptr<OH_Drawing_Bitmap>(OH_Drawing_BitmapCreate(), OH_Drawing_BitmapDestroy);
        const OH_Drawing_BitmapFormat format{COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
        OH_Drawing_BitmapBuild(bitmap.get(), width, height, &format);
        if (auto* data = OH_Drawing_BitmapGetPixels(bitmap.get())) {
            uint32_t stride = 0;
            if (OH_Drawing_BitmapGetRowBytes(bitmap.get(), &stride) == 0) memset(data, 0, height * stride);
        }
        return bitmap;
    };
    auto alpha = [](OH_Drawing_Bitmap* bitmap, int x, int y) -> uint8_t* {
        uint32_t stride = 0;
        auto* pixels = static_cast<uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap));
        return pixels && OH_Drawing_BitmapGetRowBytes(bitmap, &stride) == 0 ? pixels + y * stride + x * 4 + 3 : nullptr;
    };
    auto root = std::make_shared<SoftwareLayer>(SoftwareLayer{width,height,true});
    auto background = std::make_shared<SoftwareLayer>(SoftwareLayer{width,height,false});
    auto video = std::make_shared<SoftwareLayer>(SoftwareLayer{width,height,false});
    auto popup = std::make_shared<SoftwareLayer>(SoftwareLayer{width,height,true});
    background->parent = root;
    background->flags = 0x20000;
    background->layer = -3;
    video->parent = root;
    video->layer = -2;
    video->crop = {1,0,7,4};
    root->committedUi = makeBitmap();
    popup->committedUi = makeBitmap();
    auto* control = alpha(root->committedUi.get(),4,1);
    auto* dialog = alpha(popup->committedUi.get(),5,1);
    if (!control || !dialog) { std::puts("FRAMEWORK: TRANSPARENCY_FIXTURE_NO_UI"); return false; }
    *control = *dialog = 255;
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        childLayers.emplace_back(background);
        childLayers.emplace_back(video);
        visibleRoots = {root, popup};
    }
    VideoBounds bounds{};
    auto check = [&](bool direct, bool modal) {
        auto& top = modal ? popup : root;
        auto image = ComposeWindowLayers(*top, top->committedUi.get(),width,height,false,&bounds);
        if (!image) { std::puts("FRAMEWORK: TRANSPARENCY_FIXTURE_NO_COMPOSITION"); return false; }
        auto* map = image->bitmap.get();
        if (!alpha(map,0,0)) { std::puts("FRAMEWORK: TRANSPARENCY_FIXTURE_NO_ALPHA"); return false; }
        // Only this isolated hard-coded 8x4 test pattern reaches these checks.
        std::printf("FRAMEWORK: DIRECT_FIXTURE direct=%d modal=%d outside=%d clear=%d control=%d dialog=%d clip=%d\n",
            int(direct),int(modal),*alpha(map,0,0)==255 && *alpha(map,7,1)==255,
            *alpha(map,2,1)==0,*alpha(map,4,1)==255,*alpha(map,5,1)==255,bounds.left==1 && bounds.right==7);
        return *alpha(map,0,0)==255 && *alpha(map,7,1)==255 &&
               *alpha(map,2,1)==(direct ? 0 : 255) && *alpha(map,4,1)==255 &&
               *alpha(map,5,1)==(direct && !modal ? 0 : 255);
    };
    bool ok = check(false,false);
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        cloudProducer=video;
    }
    ok = check(true,true) && bounds.left==1 && bounds.right==7 && ok;
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        visibleRoots.pop_back();
    }
    ok = check(true,false) && ok;
    {
        std::lock_guard<std::mutex> lock(layerMutex);
        cloudProducer.reset();
        visibleRoots.clear();
        childLayers.clear();
    }
    return ok;
}

bool AuditGuestVideoSurface()
{
    using Decode = bool (*)(OHNativeWindow*, bool (*)(void*), void*);
    void* module = dlopen("libhspmedia.so", RTLD_NOW | RTLD_LOCAL);
    if (!module) { std::puts("FRAMEWORK: VIDEO_FIXTURE_LOAD_FAILED"); return false; }
    auto decode = reinterpret_cast<Decode>(dlsym(module, "AuditGuestSurfaceDecoder"));
    SoftwareLayer layer{1280, 720, false};
    auto* producer = OpenVideoWindow(layer);
    auto check = [](void* context) {
        auto& target = *static_cast<SoftwareLayer*>(context);
        for (int i = 0; i < 40 && !target.receivedVideo; ++i) {
            UpdateGuestVideoLayer(target);
            if (!target.receivedVideo) usleep(5000);
        }
        if (!target.receivedVideo || target.pixelWidth < 1280 || target.pixelHeight < 720)
            return false;
        // The synthetic IDR is uniform gray. Verify all corners including the
        // last active line, so misapplying the decoder slice padding fails.
        for (int y : {0, 359, 719}) for (int x : {0, 639, 1279}) {
            const uint8_t* px = target.pixels.data() + 4 * (size_t(y) * target.pixelWidth + x);
            for (int k = 0; k < 3; ++k) if (px[k] < 122 || px[k] > 134) return false;
            if (px[3] != 255) return false;
        }
        return true;
    };
    const bool passed = decode && producer && decode(producer, check, &layer);
    if (producer) OH_NativeWindow_NativeObjectUnreference(producer);
    dlclose(module);
    return passed;
}


int GuestSurfaceRateHint()
{
    std::lock_guard<std::mutex> lock(layerMutex);
    float rate = 0;
    // A visible fixed-rate video layer takes precedence over UI animation hints.
    bool fixed = false;
    for (const auto& weak : childLayers) {
        auto layer = weak.lock();
        if (!layer || layer->preferredRate <= 0 || layer->hidden || layer->alpha <= 0 ||
            (layer->session && layer->session->killed)) continue;
        if (fixed && !layer->fixedSource) continue;
        if (!fixed && layer->fixedSource) {
            rate = 0;
            fixed = true;
        }
        rate = std::max(rate, layer->preferredRate);
    }
    return rate == 0 ? 0 : static_cast<int>(std::round(std::clamp(rate, 1.0f, 144.0f)));
}

GuestTextStyle GetGuestPaintTextStyle(jlong paint) { return *Pointer<SolidPaint>(paint); }

bool RegisterGuestVectorGraphics(JNIEnv* env)
{
    RegisterGuestWindowFactory(AcquireGuestWindow);
    RegisterVideoTarget(SelectVideoTarget);
    jclass rect = env->FindClass("android/graphics/Rect");
    if (!rect) return false;
    rectLeft = env->GetFieldID(rect, "left", "I");
    rectTop = env->GetFieldID(rect, "top", "I");
    rectRight = env->GetFieldID(rect, "right", "I");
    rectBottom = env->GetFieldID(rect, "bottom", "I");
    env->DeleteLocalRef(rect);
    if (!rectLeft || !rectTop || !rectRight || !rectBottom) return false;

    const JNINativeMethod vector[] = {
        METHOD("nCreateGroup", "()J", NewGroup),
        METHOD("nCreateGroup", "(J)J", CopyGroup),
        METHOD("nCreateFullPath", "()J", NewFullPath),
        METHOD("nCreateFullPath", "(J)J", CopyPathNode),
        METHOD("nCreateClipPath", "()J", NewClipPath),
        METHOD("nCreateClipPath", "(J)J", CopyPathNode),
        METHOD("nCreateTree", "(J)J", NewTree),
        METHOD("nCreateTreeFromCopy", "(JJ)J", CopyTree),
        METHOD("nAddChild", "(JJ)V", AddChild),
        METHOD("nSetName", "(JLjava/lang/String;)V", SetName),
        METHOD("nUpdateGroupProperties", "(JFFFFFFF)V", SetGroup),
        METHOD("nGetGroupProperties", "(J[FI)Z", GetGroup),
        METHOD("nUpdateFullPathProperties", "(JFIFIFFFFFIII)V", SetShape),
        METHOD("nGetFullPathProperties", "(J[BI)Z", GetShape),
        METHOD("nUpdateFullPathFillGradient", "(JJ)V", UpdateGradient),
        METHOD("nUpdateFullPathStrokeGradient", "(JJ)V", UpdateGradient),
        METHOD("nGetFillColor", "(J)I", GetFillColor),
        METHOD("nGetStrokeColor", "(J)I", GetStrokeColor),
        METHOD("nSetFillColor", "(JI)V", SetFillColor),
        METHOD("nSetStrokeColor", "(JI)V", SetStrokeColor),
        METHOD("nSetPathString", "(JLjava/lang/String;I)V", SetPathString),
        METHOD("nSetPathData", "(JJ)V", SetVectorPathData),
        METHOD("nSetRendererViewportSize", "(JFF)V", SetViewport),
        METHOD("nSetRootAlpha", "(JF)Z", SetAlpha),
        METHOD("nGetRootAlpha", "(J)F", GetAlpha),
        METHOD("nSetAntiAlias", "(JZ)V", SetAntialias),
        METHOD("nDraw", "(JJJLandroid/graphics/Rect;ZZ)I", DrawVector),
    };
    const JNINativeMethod path[] = {
        METHOD("nCreatePathDataFromString", "(Ljava/lang/String;I)J", NewPathData),
        METHOD("nCreateEmptyPathData", "()J", EmptyPathData),
        METHOD("nCreatePathData", "(J)J", CopyPathData),
        METHOD("nFinalize", "(J)V", DeletePathData),
        METHOD("nSetPathData", "(JJ)V", SetPathData),
    };
    const JNINativeMethod reference[] = {
        METHOD("nIncStrong", "(J)V", IncTree),
        METHOD("nDecStrong", "(J)V", DecTree),
    };
    const JNINativeMethod drawFilter[] = {
        METHOD("nativeDestructor", "(J)V", DeleteFlagFilter),
    };
    const JNINativeMethod paintFlagsDrawFilter[] = {
        METHOD("nativeConstructor", "(II)J", CreateFlagFilter),
    };
    const JNINativeMethod canvas[] = {
        METHOD("nSetDrawFilter", "(JJ)V", SetCanvasDrawFilter),
        METHOD("nGetNativeFinalizer", "()J", CanvasFinalizer),
        METHOD("nSetCompatibilityVersion", "(I)V", CanvasCompatibility),
        METHOD("nInitRaster", "(J)J", InitRaster), METHOD("nSetBitmap", "(JJ)V", SetCanvasBitmap),
        METHOD("nIsOpaque", "(J)Z", CanvasOpaque),
        METHOD("nGetWidth", "(J)I", CanvasWidth), METHOD("nGetHeight", "(J)I", CanvasHeight),
        METHOD("nSave", "(JI)I", CanvasSave), METHOD("nRestore", "(J)Z", CanvasRestore),
        METHOD("nSaveLayerAlpha", "(JFFFFII)I", CanvasSaveLayerAlpha),
        METHOD("nSaveLayer", "(JFFFFJI)I", CanvasSaveLayer),
        METHOD("nRestoreToCount", "(JI)V", CanvasRestoreTo), METHOD("nGetSaveCount", "(J)I", CanvasSaveCount),
        METHOD("nTranslate", "(JFF)V", CanvasTranslate), METHOD("nScale", "(JFF)V", CanvasScale),
        METHOD("nRotate", "(JF)V", CanvasRotate), METHOD("nSkew", "(JFF)V", CanvasSkew),
        METHOD("nConcat", "(JJ)V", CanvasConcat), METHOD("nSetMatrix", "(JJ)V", CanvasSetMatrix),
        METHOD("nGetMatrix", "(JJ)V", CanvasGetMatrix),
        METHOD("nClipPath", "(JJI)Z", CanvasClipPath), METHOD("nQuickReject", "(JJ)Z", CanvasRejectPath),
        METHOD("nClipRect", "(JFFFFI)Z", CanvasClip), METHOD("nQuickReject", "(JFFFF)Z", CanvasReject),
        METHOD("nGetClipBounds", "(JLandroid/graphics/Rect;)Z", CanvasClipBounds),
    };
    const JNINativeMethod paint[] = {
        METHOD("nGetNativeFinalizer", "()J", PaintFinalizer),
        METHOD("nInit", "()J", InitPaint),
        METHOD("nInitWithPaint", "(J)J", CopyPaint),
        METHOD("nReset", "(J)V", ResetPaint),
        METHOD("nSet", "(JJ)V", SetPaint),
        METHOD("nSetFlags", "(JI)V", SetPaintFlags),
        METHOD("nGetFlags", "(J)I", GetPaintFlags),
        METHOD("nGetHinting", "(J)I", GetPaintHinting), METHOD("nSetHinting", "(JI)V", SetPaintHinting),
        METHOD("nSetColor", "(JI)V", SetPaintColor),
        METHOD("nSetShadowLayer", "(JFFFJJ)V", SetPaintShadowLayer),
        METHOD("nHasShadowLayer", "(J)Z", HasPaintShadowLayer),
        METHOD("nSetPathEffect", "(JJ)J", SetPaintPathEffect),
        METHOD("nSetShader", "(JJ)J", SetPaintShader),
        METHOD("nSetColorFilter", "(JJ)J", SetPaintColorFilter),
        METHOD("nSetXfermode", "(JI)V", SetPaintBlendMode),
        METHOD("nGetTextSize", "(J)F", GetTextSize), METHOD("nSetTextSize", "(JF)V", SetTextSize),
        METHOD("nGetTextScaleX", "(J)F", GetTextScaleX), METHOD("nSetTextScaleX", "(JF)V", SetTextScaleX),
        METHOD("nGetTextSkewX", "(J)F", GetTextSkewX), METHOD("nSetTextSkewX", "(JF)V", SetTextSkewX),
        METHOD("nSetTypeface", "(JJ)V", SetTypeface),
        METHOD("nSetElegantTextHeight", "(JZ)V", SetElegantTextHeight),
        METHOD("nIsElegantTextHeight", "(J)Z", IsElegantTextHeight),
        METHOD("nGetStyle", "(J)I", GetStyle), METHOD("nSetStyle", "(JI)V", SetStyle),
        METHOD("nGetStrokeMiter", "(J)F", GetStrokeMiter), METHOD("nSetStrokeMiter", "(JF)V", SetStrokeMiter),
        METHOD("nGetStrokeCap", "(J)I", GetStrokeCap), METHOD("nSetStrokeCap", "(JI)V", SetStrokeCap),
        METHOD("nGetStrokeJoin", "(J)I", GetStrokeJoin), METHOD("nSetStrokeJoin", "(JI)V", SetStrokeJoin),
        METHOD("nGetStrokeWidth", "(J)F", GetStrokeWidth), METHOD("nSetStrokeWidth", "(JF)V", SetStrokeWidth),
        METHOD("nGetTextAlign", "(J)I", GetTextAlign), METHOD("nSetTextAlign", "(JI)V", SetTextAlign),
        METHOD("nGetLetterSpacing", "(J)F", GetLetterSpacing), METHOD("nSetLetterSpacing", "(JF)V", SetLetterSpacing),
        METHOD("nGetWordSpacing", "(J)F", GetWordSpacing), METHOD("nSetWordSpacing", "(JF)V", SetWordSpacing),
        METHOD("nGetStartHyphenEdit", "(J)I", GetStartHyphen), METHOD("nGetEndHyphenEdit", "(J)I", GetEndHyphen),
        METHOD("nSetStartHyphenEdit", "(JI)V", SetStartHyphen), METHOD("nSetEndHyphenEdit", "(JI)V", SetEndHyphen),
        METHOD("nEqualsForTextMeasurement", "(JJ)Z", EqualsTextMeasurement),
        METHOD("nAscent", "(J)F", TextAscent), METHOD("nDescent", "(J)F", TextDescent),
        METHOD("nGetFontMetrics", "(JLandroid/graphics/Paint$FontMetrics;)F", FontMetrics),
        METHOD("nGetFontMetricsInt", "(JLandroid/graphics/Paint$FontMetricsInt;)I", FontMetricsInt),
        METHOD("nGetTextAdvances", "(JLjava/lang/String;IIIII[FI)F", TextAdvancesString),
        METHOD("nGetTextAdvances", "(J[CIIIII[FI)F", TextAdvancesArray),
        METHOD("nGetStringBounds", "(JLjava/lang/String;IIILandroid/graphics/Rect;)V", TextBoundsString),
        METHOD("nGetCharArrayBounds", "(J[CIIILandroid/graphics/Rect;)V", TextBoundsArray),
        METHOD("nGetUnderlinePosition", "(J)F", UnderlinePosition),
        METHOD("nGetUnderlineThickness", "(J)F", UnderlineThickness),
        METHOD("nGetStrikeThruPosition", "(J)F", StrikePosition),
        METHOD("nGetStrikeThruThickness", "(J)F", StrikeThickness),
        METHOD("nSetUnderlineText", "(JZ)V", SetPaintFlag<8>),
        METHOD("nSetStrikeThruText", "(JZ)V", SetPaintFlag<16>),
        METHOD("nGetRunAdvance", "(J[CIIIIZI)F", TextRunAdvance),
        METHOD("nGetTextRunCursor", "(J[CIIIII)I", TextRunCursor<jcharArray>),
        METHOD("nGetTextRunCursor", "(JLjava/lang/String;IIIII)I", TextRunCursor<jstring>),
        METHOD("nGetOffsetForAdvance", "(J[CIIIIZF)I", TextOffsetForAdvance),
        METHOD("nHasGlyph", "(JILjava/lang/String;)Z", TextHasGlyph),
        METHOD("nSetFakeBoldText", "(JZ)V", SetPaintFlag<0x20>),
        METHOD("nSetLinearText", "(JZ)V", SetPaintFlag<0x40>),
        METHOD("nSetSubpixelText", "(JZ)V", SetPaintFlag<0x80>),
        METHOD("nSetAlpha", "(JI)V", SetPaintAlpha),
        METHOD("nSetAntiAlias", "(JZ)V", SetPaintFlag<1>),
        METHOD("nSetFilterBitmap", "(JZ)V", SetPaintFlag<2>),
        METHOD("nSetDither", "(JZ)V", SetPaintFlag<4>),
        METHOD("nSetTextLocales", "(JLjava/lang/String;)I", InternPaintLocale),
        METHOD("nSetTextLocalesByMinikinLocaleListId", "(JI)V", SetPaintLocale),
    };
    const JNINativeMethod baseCanvas[] = {
        METHOD("nDrawText", "(JLjava/lang/String;IIFFIJ)V", DrawTextString),
        METHOD("nDrawText", "(J[CIIFFIJ)V", DrawTextArray),
        METHOD("nDrawTextRun", "(JLjava/lang/String;IIIIFFZJ)V", DrawTextRunString),
        METHOD("nDrawTextRun", "(J[CIIIIFFZJJ)V", DrawTextRunArray),
        METHOD("nDrawColor", "(JII)V", CanvasColor),
        METHOD("nDrawLine", "(JFFFFJ)V", DrawGuestLine),
        METHOD("nDrawRect", "(JFFFFJ)V", DrawSolidRect),
        METHOD("nDrawRoundRect", "(JFFFFFFJ)V", DrawSolidRoundRect),
        METHOD("nDrawPath", "(JJJ)V", DrawGuestPath),
        METHOD("nDrawOval", "(JFFFFJ)V", DrawOval), METHOD("nDrawCircle", "(JFFFJ)V", DrawCircle),
        METHOD("nDrawNinePatch", "(JJJFFFFJII)V", DrawNinePatch),
        METHOD("nDrawBitmap", "(JJFFJIII)V", DrawBitmapAt),
        METHOD("nDrawBitmapMatrix", "(JJJJ)V", DrawBitmapMatrix),
        METHOD("nDrawBitmap", "(JJFFFFFFFFJII)V", DrawBitmapRect),
    };
    const JNINativeMethod pathEffect[] = { METHOD("nativeDestructor", "(J)V", DeletePathEffect) };
    const JNINativeMethod dash[] = { METHOD("nativeCreate", "([FF)J", CreateDashEffect) };
    const JNINativeMethod corner[] = { METHOD("nativeCreate", "(F)J", CreateCornerEffect) };
    const JNINativeMethod discrete[] = { METHOD("nativeCreate", "(FF)J", CreateDiscreteEffect) };
    const JNINativeMethod shapeDash[] = { METHOD("nativeCreate", "(JFFI)J", CreateShapeDashEffect) };
    const JNINativeMethod compose[] = {
        METHOD("nativeCreate", "(JJ)J", CombinePathEffects<OH_Drawing_CreateComposePathEffect>)
    };
    const JNINativeMethod sum[] = {
        METHOD("nativeCreate", "(JJ)J", CombinePathEffects<OH_Drawing_CreateSumPathEffect>)
    };
    const JNINativeMethod shader[] = { METHOD("nativeGetFinalizer", "()J", ShaderFinalizer) };
    const JNINativeMethod bitmapShader[] = { METHOD("nativeCreate", "(JJII)J", CreateBitmapShader) };
    const JNINativeMethod gradient[] = { METHOD("nativeCreate", "(JFFFF[J[FIJ)J", CreateLinearGradient) };
    const JNINativeMethod colorFilter[] = { METHOD("nativeGetFinalizer", "()J", ColorFilterFinalizer) };
    const JNINativeMethod porterDuff[] = { METHOD("native_CreateBlendModeFilter", "(II)J", CreateBlendColorFilter) };
    const JNINativeMethod audit[] = {
        METHOD("createVectorAuditCanvas", "(II)J", MakeAuditCanvas),
        METHOD("readVectorAuditPixels", "(J)[I", ReadAuditPixels),
        METHOD("discardVectorAuditCanvas", "(J)V", DiscardAuditCanvas),
    };
    const JNINativeMethod surface[] = {
        METHOD("nativeCreateFromSurfaceControl", "(J)J", CopySurface),
        METHOD("nativeGetFromSurfaceControl", "(JJ)J", GetSurface),
        METHOD("nativeLockCanvas", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)J", LockSurface),
        METHOD("nativeUnlockCanvasAndPost", "(JLandroid/graphics/Canvas;)V", PostSurface),
        METHOD("nativeRelease", "(J)V", ReleaseWindow), METHOD("nativeIsValid", "(J)Z", IsSurfaceValid),
        METHOD("nativeGetNextFrameNumber", "(J)J", NextSurfaceFrame),
        METHOD("nativeSetFrameRate", "(JFI)I", SetSurfaceFrameRate),
        METHOD("nativeGetWidth", "(J)I", SurfaceWidth), METHOD("nativeGetHeight", "(J)I", SurfaceHeight),
        METHOD("nativeForceScopedDisconnect", "(J)I", ForceSurfaceDisconnect),
    };
    const JNINativeMethod control[] = {
        METHOD("nativeCreate", "(Landroid/view/SurfaceSession;Ljava/lang/String;IIIIJLandroid/os/Parcel;)J", CreateControl),
        METHOD("nativeGetHandle", "(J)J", SurfaceHandle),
        METHOD("nativeCopyFromSurfaceControl", "(J)J", CopySurface),
        METHOD("nativeRelease", "(J)V", ReleaseWindow),
        METHOD("nativeCreateTransaction", "()J", CreateTransaction),
        METHOD("nativeGetNativeTransactionFinalizer", "()J", TransactionFinalizer),
        METHOD("nativeApplyTransaction", "(JZ)V", ApplyTransaction),
        METHOD("nativeMergeTransaction", "(JJ)V", MergeTransactions),
        METHOD("nativeDeferTransactionUntil", "(JJJJ)V", DeferControlTransaction),
        METHOD("nativeDeferTransactionUntilSurface", "(JJJJ)V", DeferControlTransaction),
        METHOD("nativeSetFlags", "(JJII)V", SetControlFlags),
        METHOD("nativeSetLayer", "(JJI)V", SetControlLayer),
        METHOD("nativeSetRelativeLayer", "(JJJI)V", SetRelativeControlLayer),
        METHOD("nativeReparent", "(JJJ)V", ReparentControl),
        METHOD("nativeSetPosition", "(JJFF)V", SetControlPosition),
        METHOD("nativeSetMatrix", "(JJFFFF)V", SetControlMatrix),
        METHOD("nativeSetWindowCrop", "(JJIIII)V", SetControlCrop),
        METHOD("nativeSetSize", "(JJII)V", SetControlSize),
        METHOD("nativeSetAlpha", "(JJF)V", SetControlAlpha),
        METHOD("nativeSetCornerRadius", "(JJF)V", SetControlCornerRadius),
        METHOD("nativeSetColor", "(JJ[F)V", SetControlColor),
    };
    const JNINativeMethod session[] = {
        METHOD("nativeCreate", "()J", CreateSession), METHOD("nativeDestroy", "(J)V", DestroySession),
        METHOD("nativeKill", "(J)V", KillSession),
    };
    const JNINativeMethod patches[] = {
        METHOD("isNinePatchChunk", "([B)Z", IsPatch), METHOD("validateNinePatchChunk", "([B)J", ValidatePatch),
        METHOD("nativeFinalize", "(J)V", DeletePatch), METHOD("nativeGetTransparentRegion", "(JJLandroid/graphics/Rect;)J", PatchTransparentRegion)
    };
    const JNINativeMethod windows[] = {
        METHOD("setVisibleWindows", "([Ljava/lang/Object;)V", SetVisibleWindows),
        METHOD("attachSurface", "(Ljava/lang/Object;IIZ)V", AttachSurface),
        METHOD("commitSurface", "()Z", CommitSurface),
        METHOD("refreshVideoSurface", "()V", RefreshVideoSurface),
        METHOD("auditVideoPlanes", "()Z", AuditVideoPlanes),
    };
    jclass canvasClass = env->FindClass("android/graphics/BaseCanvas");
    jclass controlClass = env->FindClass("android/view/SurfaceControl");
    jclass sessionClass = env->FindClass("android/view/SurfaceSession");
    if (!canvasClass || !controlClass || !sessionClass) return false;
    canvasHandle = env->GetFieldID(canvasClass, "mNativeCanvasWrapper", "J");
    controlHandle = env->GetFieldID(controlClass, "mNativeObject", "J");
    controlWidth = env->GetFieldID(controlClass, "mWidth", "I");
    controlHeight = env->GetFieldID(controlClass, "mHeight", "I");
    assignControl = env->GetMethodID(controlClass, "assignNativeObject", "(JLjava/lang/String;)V");
    sessionHandle = env->GetFieldID(sessionClass, "mNativeClient", "J");
    env->DeleteLocalRef(canvasClass);
    env->DeleteLocalRef(controlClass);
    env->DeleteLocalRef(sessionClass);
    if (!canvasHandle || !controlHandle || !controlWidth || !controlHeight || !assignControl || !sessionHandle) return false;
    const JNINativeMethod activityThread[] = {
        METHOD("nPurgePendingResources", "()V", PurgePendingResources),
    };
    return Register(env, "android/app/ActivityThread", activityThread)
        && Register(env, "android/graphics/drawable/VectorDrawable", vector)
        && Register(env, "android/util/PathParser", path)
        && Register(env, "com/android/internal/util/VirtualRefBasePtr", reference)
        && Register(env, "android/graphics/DrawFilter", drawFilter)
        && Register(env, "android/graphics/PaintFlagsDrawFilter", paintFlagsDrawFilter)
        && Register(env, "android/graphics/Canvas", canvas)
        && Register(env, "android/graphics/Paint", paint)
        && Register(env, "android/graphics/PathEffect", pathEffect)
        && Register(env, "android/graphics/DashPathEffect", dash)
        && Register(env, "android/graphics/CornerPathEffect", corner)
        && Register(env, "android/graphics/DiscretePathEffect", discrete)
        && Register(env, "android/graphics/PathDashPathEffect", shapeDash)
        && Register(env, "android/graphics/ComposePathEffect", compose)
        && Register(env, "android/graphics/SumPathEffect", sum)
        && Register(env, "android/graphics/Shader", shader)
        && Register(env, "android/graphics/BitmapShader", bitmapShader)
        && Register(env, "android/graphics/LinearGradient", gradient)
        && Register(env, "android/graphics/ColorFilter", colorFilter)
        && Register(env, "android/graphics/PorterDuffColorFilter", porterDuff)
        && Register(env, "android/graphics/BaseCanvas", baseCanvas)
        && Register(env, "android/graphics/NinePatch", patches)
        && RegisterGuestBitmapGraphics(env)
        && Register(env, "android/view/Surface", surface)
        && Register(env, "android/view/SurfaceControl", control)
        && Register(env, "android/view/SurfaceSession", session)
        && Register(env, "org/example/frameworkprobe/GuestWindowService", windows)
        && Register(env, "org/example/frameworkprobe/CloudStartupDiagnostic", audit);
}


void InstallCloudWindow(OHNativeWindow* window) {
    std::lock_guard<std::mutex> lock(layerMutex);
    cloudWindow = window;
    cloudProducer.reset();
}
