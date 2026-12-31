#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <vector>

#include "framework_text.h"

namespace {
template <class T>
T* Ptr(jlong value) {
    return reinterpret_cast<T*>(value);
}
template <class T>
jlong Address(T* value) {
    return reinterpret_cast<jlong>(value);
}
void Error(JNIEnv* env, const char* message) {
    env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), message);
}
std::u16string ReadText(JNIEnv* env, jcharArray text) {
    if (!text) {
        Error(env, "Missing measured text");
        return {};
    }
    std::u16string result(env->GetArrayLength(text), u'\0');
    env->GetCharArrayRegion(text, 0, result.size(), reinterpret_cast<jchar*>(result.data()));
    return result;
}
struct StyleRun {
    GuestTextStyle style;
    int start, end;
    float replacement = -1;
};
struct MeasuredBuilder {
    std::vector<StyleRun> runs;
};
struct Measured {
    std::vector<float> widths, ascents, descents;
    float Width(int start, int end) const {
        if (start < 0 || end < start || size_t(end) > widths.size())
            return 0;
        return std::accumulate(widths.begin() + start, widths.begin() + end, 0.f);
    }
    void Metrics(int start, int end, float& ascent, float& descent) const {
        if (start < 0 || end <= start || size_t(end) > widths.size())
            return;
        ascent = *std::min_element(ascents.begin() + start, ascents.begin() + end);
        descent = *std::max_element(descents.begin() + start, descents.begin() + end);
    }
};
struct Breaker {
    std::vector<int> indents;
};
struct Line {
    int end;
    float width, ascent, descent;
    int flags;
};
struct BreakResult {
    std::vector<Line> lines;
};
template <class T>
void Release(void* pointer) {
    delete static_cast<T*>(pointer);
}
template <class T>
jlong Finalizer() {
    return Address(&Release<T>);
}

jlong InitBuilder(JNIEnv*, jclass) {
    return Address(new MeasuredBuilder());
}
void FreeBuilder(JNIEnv*, jclass, jlong ptr) {
    delete Ptr<MeasuredBuilder>(ptr);
}
void Style(JNIEnv* env, jclass, jlong builder, jlong paint, jint start, jint end, jboolean) {
    if (!builder || !paint || start < 0 || end <= start) {
        Error(env, "Invalid measured style run");
        return;
    }
    Ptr<MeasuredBuilder>(builder)->runs.push_back({GetGuestPaintTextStyle(paint), start, end});
}
void Replacement(JNIEnv* env, jclass, jlong builder, jlong paint, jint start, jint end, jfloat width) {
    if (!builder || !paint || start < 0 || end <= start || width < 0) {
        Error(env, "Invalid measured replacement run");
        return;
    }
    Ptr<MeasuredBuilder>(builder)->runs.push_back({GetGuestPaintTextStyle(paint), start, end, width});
}
jlong BuildMeasured(JNIEnv* env, jclass, jlong builder, jlong, jcharArray text, jboolean, jboolean) {
    auto source = ReadText(env, text);
    if (env->ExceptionCheck())
        return 0;
    auto measured = std::make_unique<Measured>();
    measured->widths.resize(source.size());
    measured->ascents.resize(source.size());
    measured->descents.resize(source.size());
    for (const auto& run : Ptr<MeasuredBuilder>(builder)->runs) {
        if (size_t(run.end) > source.size()) {
            Error(env, "Measured style run exceeds text");
            return 0;
        }
        auto metrics = GuestFontMetrics(run.style);
        std::fill(measured->ascents.begin() + run.start, measured->ascents.begin() + run.end, metrics.ascent);
        std::fill(measured->descents.begin() + run.start, measured->descents.begin() + run.end,
                  metrics.descent);
        if (run.replacement >= 0) {
            measured->widths[run.start] = run.replacement;
        } else {
            std::vector<float> widths;
            GuestTextAdvances(run.style, source.substr(run.start, run.end - run.start), &widths);
            std::copy(widths.begin(), widths.end(), measured->widths.begin() + run.start);
        }
    }
    return Address(measured.release());
}
jfloat Width(jlong ptr, jint start, jint end) {
    return Ptr<Measured>(ptr)->Width(start, end);
}
jfloat CharWidth(jlong ptr, jint index) {
    return Ptr<Measured>(ptr)->Width(index, index + 1);
}
jint Memory(jlong ptr) {
    return sizeof(Measured) + 3 * sizeof(float) * Ptr<Measured>(ptr)->widths.size();
}
void Bounds(JNIEnv* env, jclass, jlong ptr, jcharArray, jint start, jint end, jobject rect) {
    auto* measured = Ptr<Measured>(ptr);
    float ascent = 0, descent = 0;
    measured->Metrics(start, end, ascent, descent);
    jclass type = env->GetObjectClass(rect);
    env->CallVoidMethod(rect, env->GetMethodID(type, "set", "(IIII)V"), 0, jint(std::floor(ascent)),
                        jint(std::ceil(measured->Width(start, end))), jint(std::ceil(descent)));
    env->DeleteLocalRef(type);
}

jlong InitBreaker(JNIEnv* env, jclass, jint, jint, jboolean, jintArray indents) {
    auto result = std::make_unique<Breaker>();
    if (indents) {
        result->indents.resize(env->GetArrayLength(indents));
        env->GetIntArrayRegion(indents, 0, result->indents.size(), result->indents.data());
    }
    return env->ExceptionCheck() ? 0 : Address(result.release());
}
std::vector<bool> LegalBreaks(JNIEnv* env, const std::u16string& text) {
    std::vector<bool> legal(text.size() + 1, false);
    jclass iteratorType = env->FindClass("android/icu/text/BreakIterator");
    if (!iteratorType)
        return legal;
    jmethodID create =
        env->GetStaticMethodID(iteratorType, "getLineInstance", "()Landroid/icu/text/BreakIterator;");
    jmethodID setText = env->GetMethodID(iteratorType, "setText", "(Ljava/lang/String;)V");
    jmethodID next = env->GetMethodID(iteratorType, "next", "()I");
    if (env->ExceptionCheck())
        return legal;
    jobject iterator = env->CallStaticObjectMethod(iteratorType, create);
    jstring string = env->NewString(reinterpret_cast<const jchar*>(text.data()), text.size());
    if (!iterator || env->ExceptionCheck())
        return legal;
    env->CallVoidMethod(iterator, setText, string);
    while (!env->ExceptionCheck()) {
        jint offset = env->CallIntMethod(iterator, next);
        if (offset < 0 || size_t(offset) > text.size())
            break;
        legal[offset] = true;
    }
    legal.back() = true;
    env->DeleteLocalRef(iterator);
    env->DeleteLocalRef(string);
    env->DeleteLocalRef(iteratorType);
    return legal;
}
float TabWidth(float position, const std::vector<float>& stops, float interval) {
    for (float stop : stops)
        if (stop > position)
            return stop - position;
    if (interval <= 0)
        interval = 20;
    return (std::floor(position / interval) + 1) * interval - position;
}
bool TrailingSpace(char16_t ch) {
    return ch == u' ' || ch == u'\t' || ch == u'\n' || ch == u'\r';
}
int CharacterEnd(const std::u16string& text, int index) {
    if (index + 1 < int(text.size()) && text[index] >= 0xd800 && text[index] <= 0xdbff &&
        text[index + 1] >= 0xdc00 && text[index + 1] <= 0xdfff)
        return index + 2;
    return index + 1;
}
jlong Compute(JNIEnv* env, jclass, jlong breakerHandle, jcharArray chars, jlong measuredHandle, jint length,
              jfloat firstWidth, jint firstCount, jfloat restWidth, jfloatArray variableTabs,
              jfloat defaultTab, jint indentOffset) {
    auto source = ReadText(env, chars);
    auto* measured = Ptr<Measured>(measuredHandle);
    if (!measured || length < 0 || size_t(length) > source.size() ||
        size_t(length) > measured->widths.size()) {
        Error(env, "Invalid line break input");
        return 0;
    }
    source.resize(length);
    auto legal = LegalBreaks(env, source);
    if (env->ExceptionCheck())
        return 0;
    std::vector<float> stops;
    if (variableTabs) {
        stops.resize(env->GetArrayLength(variableTabs));
        env->GetFloatArrayRegion(variableTabs, 0, stops.size(), stops.data());
        if (env->ExceptionCheck())
            return 0;
    }
    auto result = std::make_unique<BreakResult>();
    const auto& indents = Ptr<Breaker>(breakerHandle)->indents;
    for (int start = 0; start < length;) {
        int lineNumber = result->lines.size();
        float capacity = lineNumber < firstCount ? firstWidth : restWidth;
        if (!indents.empty())
            capacity -= indents[std::clamp(lineNumber + indentOffset, 0, int(indents.size()) - 1)];
        capacity = std::max(0.f, capacity);
        int end = start, lastLegal = start;
        float width = 0;
        for (int index = start; index < length;) {
            const int next = CharacterEnd(source, index);
            if (source[index] == u'\n') {
                end = next;
                break;
            }
            float advance =
                source[index] == u'\t' ? TabWidth(width, stops, defaultTab) : measured->Width(index, next);
            if (width + advance > capacity && end > start) {
                if (lastLegal > start)
                    end = lastLegal;
                break;
            }
            width += advance;
            end = next;
            if (legal[end])
                lastLegal = end;
            index = next;
        }
        if (end <= start)
            end = CharacterEnd(source, start);
        float actual = 0, visible = 0, ascent = 0, descent = 0;
        int flags = 0;
        for (int index = start; index < end;) {
            const int next = CharacterEnd(source, index);
            if (source[index] == u'\t') {
                actual += TabWidth(actual, stops, defaultTab);
                flags |= 0x20000000;
            } else if (source[index] != u'\n' && source[index] != u'\r')
                actual += measured->Width(index, next);
            if (!TrailingSpace(source[index]))
                visible = actual;
            index = next;
        }
        measured->Metrics(start, end, ascent, descent);
        result->lines.push_back({end, visible, ascent, descent, flags});
        start = end;
    }
    return Address(result.release());
}
jint LineCount(jlong result) {
    return Ptr<BreakResult>(result)->lines.size();
}
template <typename T, T Line::*Field>
T GetLine(jlong result, jint index) {
    const auto& lines = Ptr<BreakResult>(result)->lines;
    return index >= 0 && size_t(index) < lines.size() ? lines[index].*Field : T{};
}
#define METHOD(name, sig, fn) \
    { const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn) }
template <size_t N>
bool Register(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[N]) {
    jclass type = env->FindClass(name);
    if (!type)
        return false;
    const bool ok = env->RegisterNatives(type, methods, N) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok && !env->ExceptionCheck();
}
}  // namespace
bool RegisterGuestTextLayout(JNIEnv* env) {
    const JNINativeMethod measured[] = {
        METHOD("nGetReleaseFunc", "()J", Finalizer<Measured>), METHOD("nGetWidth", "(JII)F", Width),
        METHOD("nGetCharWidthAt", "(JI)F", CharWidth), METHOD("nGetMemoryUsage", "(J)I", Memory),
        METHOD("nGetBounds", "(J[CIILandroid/graphics/Rect;)V", Bounds)};
    const JNINativeMethod builder[] = {
        METHOD("nInitBuilder", "()J", InitBuilder), METHOD("nFreeBuilder", "(J)V", FreeBuilder),
        METHOD("nAddStyleRun", "(JJIIZ)V", Style), METHOD("nAddReplacementRun", "(JJIIF)V", Replacement),
        METHOD("nBuildMeasuredText", "(JJ[CZZ)J", BuildMeasured)};
    const JNINativeMethod breaker[] = {METHOD("nGetReleaseFunc", "()J", Finalizer<Breaker>),
                                       METHOD("nGetReleaseResultFunc", "()J", Finalizer<BreakResult>),
                                       METHOD("nInit", "(IIZ[I)J", InitBreaker),
                                       METHOD("nComputeLineBreaks", "(J[CJIFIF[FFI)J", Compute),
                                       METHOD("nGetLineCount", "(J)I", LineCount),
                                       METHOD("nGetLineBreakOffset", "(JI)I", (GetLine<jint, &Line::end>)),
                                       METHOD("nGetLineFlag", "(JI)I", (GetLine<jint, &Line::flags>)),
                                       METHOD("nGetLineWidth", "(JI)F", (GetLine<jfloat, &Line::width>)),
                                       METHOD("nGetLineAscent", "(JI)F", (GetLine<jfloat, &Line::ascent>)),
                                       METHOD("nGetLineDescent", "(JI)F", (GetLine<jfloat, &Line::descent>))};
    return Register(env, "android/graphics/text/MeasuredText", measured) &&
           Register(env, "android/graphics/text/MeasuredText$Builder", builder) &&
           Register(env, "android/graphics/text/LineBreaker", breaker);
}
