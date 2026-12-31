#include <native_drawing/drawing_matrix.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "jni.h"

namespace {
constexpr int AxisCount = 64;
struct PointerSample {
    jint id = 0;
    jint tool = 0;
    std::array<jfloat, AxisCount> axes{};
};
struct Sample {
    jlong time = 0;
    std::vector<PointerSample> pointers;
};
struct Touch {
    jint id = 0, device = 0, source = 0, display = 0, action = 0, flags = 0, edge = 0;
    jint meta = 0, buttons = 0, classification = 0, actionButton = 0;
    jfloat xOffset = 0, yOffset = 0, xPrecision = 1, yPrecision = 1;
    jfloat cursorX = NAN, cursorY = NAN;
    jlong down = 0;
    std::vector<Sample> samples;
};
std::atomic<jint> nextId{1};
Touch& Event(jlong address) {
    return *reinterpret_cast<Touch*>(address);
}
const Sample& At(const Touch& event, jint history) {
    return history >= 0 && size_t(history) + 1 < event.samples.size() ? event.samples[history]
                                                                      : event.samples.back();
}
void BadArgument(JNIEnv* env, const char* message) {
    env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), message);
}

Sample ReadSample(JNIEnv* env, jlong time, jint count, jobjectArray properties, jobjectArray coords,
                  const Sample* previous = nullptr) {
    Sample sample{time, {}};
    sample.pointers.reserve(count);
    for (jint i = 0; i < count; ++i) {
        PointerSample pointer;
        if (previous) {
            pointer.id = previous->pointers[i].id;
            pointer.tool = previous->pointers[i].tool;
        } else {
            jobject item = env->GetObjectArrayElement(properties, i);
            jclass type = env->GetObjectClass(item);
            pointer.id = env->GetIntField(item, env->GetFieldID(type, "id", "I"));
            pointer.tool = env->GetIntField(item, env->GetFieldID(type, "toolType", "I"));
            env->DeleteLocalRef(type);
            env->DeleteLocalRef(item);
        }
        jobject item = env->GetObjectArrayElement(coords, i);
        jclass type = env->GetObjectClass(item);
        jmethodID getAxis = env->GetMethodID(type, "getAxisValue", "(I)F");
        for (int axis = 0; axis < AxisCount; ++axis)
            pointer.axes[axis] = env->CallFloatMethod(item, getAxis, axis);
        env->DeleteLocalRef(type);
        env->DeleteLocalRef(item);
        sample.pointers.push_back(pointer);
        if (env->ExceptionCheck())
            break;
    }
    return sample;
}

jlong Initialize(JNIEnv* env, jclass, jlong address, jint device, jint source, jint display, jint action,
                 jint flags, jint edge, jint meta, jint buttons, jint classification, jfloat xOffset,
                 jfloat yOffset, jfloat xPrecision, jfloat yPrecision, jlong down, jlong time, jint count,
                 jobjectArray properties, jobjectArray coords) {
    if (count < 1 || count > 32 || !properties || !coords || env->GetArrayLength(properties) < count ||
        env->GetArrayLength(coords) < count) {
        BadArgument(env, "Invalid touch pointer arrays");
        return 0;
    }
    Touch event;
    event.id = nextId++;
    event.device = device;
    event.source = source;
    event.display = display;
    event.action = action;
    event.flags = flags;
    event.edge = edge;
    event.meta = meta;
    event.buttons = buttons;
    event.classification = classification;
    event.xOffset = xOffset;
    event.yOffset = yOffset;
    event.xPrecision = xPrecision;
    event.yPrecision = yPrecision;
    event.down = down;
    auto sample = ReadSample(env, time, count, properties, coords);
    if (env->ExceptionCheck())
        return 0;
    // Android stores raw coordinates and applies the offset when reporting local coordinates.
    for (auto& pointer : sample.pointers) {
        pointer.axes[0] -= xOffset;
        pointer.axes[1] -= yOffset;
    }
    event.samples.push_back(std::move(sample));
    auto* target = address ? &Event(address) : new Touch();
    *target = std::move(event);
    return reinterpret_cast<jlong>(target);
}
void Dispose(JNIEnv*, jclass, jlong address) {
    delete reinterpret_cast<Touch*>(address);
}
jlong Copy(jlong destination, jlong source, jboolean history) {
    Touch event = Event(source);
    if (!history && event.samples.size() > 1)
        event.samples.erase(event.samples.begin(), event.samples.end() - 1);
    auto* target = destination ? &Event(destination) : new Touch();
    *target = std::move(event);
    return reinterpret_cast<jlong>(target);
}
void AddBatch(JNIEnv* env, jclass, jlong address, jlong time, jobjectArray coords, jint meta) {
    auto& event = Event(address);
    jint count = event.samples.back().pointers.size();
    if (!coords || env->GetArrayLength(coords) < count) {
        BadArgument(env, "Invalid touch batch");
        return;
    }
    auto sample = ReadSample(env, time, count, nullptr, coords, &event.samples.back());
    if (env->ExceptionCheck())
        return;
    for (auto& pointer : sample.pointers) {
        pointer.axes[0] -= event.xOffset;
        pointer.axes[1] -= event.yOffset;
    }
    event.meta |= meta;
    event.samples.push_back(std::move(sample));
}

// Android 11 marks scalar MotionEvent accessors @CriticalNative. They receive no JNIEnv or jclass.
template <typename T, T Touch::*Field>
T Get(jlong address) {
    return Event(address).*Field;
}
template <typename T, T Touch::*Field>
void Set(jlong address, T value) {
    Event(address).*Field = value;
}
jint Count(jlong address) {
    return Event(address).samples.back().pointers.size();
}
jint HistorySize(jlong address) {
    return Event(address).samples.size() - 1;
}
jlong Time(JNIEnv*, jclass, jlong address, jint history) {
    return At(Event(address), history).time;
}
jint PointerId(JNIEnv*, jclass, jlong address, jint index) {
    return Event(address).samples.back().pointers.at(index).id;
}
jint ToolType(JNIEnv*, jclass, jlong address, jint index) {
    return Event(address).samples.back().pointers.at(index).tool;
}
jint FindPointer(jlong address, jint id) {
    const auto& pointers = Event(address).samples.back().pointers;
    for (size_t i = 0; i < pointers.size(); ++i)
        if (pointers[i].id == id)
            return i;
    return -1;
}
jfloat RawAxis(JNIEnv* env, jclass, jlong address, jint axis, jint pointer, jint history) {
    const auto& sample = At(Event(address), history);
    if (pointer < 0 || size_t(pointer) >= sample.pointers.size() || axis < 0 || axis >= AxisCount) {
        BadArgument(env, "Invalid touch coordinate index");
        return 0;
    }
    return sample.pointers[pointer].axes[axis];
}
jfloat Axis(JNIEnv* env, jclass cls, jlong address, jint axis, jint pointer, jint history) {
    const auto& event = Event(address);
    return RawAxis(env, cls, address, axis, pointer, history) + (axis == 0   ? event.xOffset
                                                                 : axis == 1 ? event.yOffset
                                                                             : 0);
}
void Coordinates(JNIEnv* env, jclass cls, jlong address, jint pointer, jint history, jobject output) {
    jclass type = env->GetObjectClass(output);
    env->CallVoidMethod(output, env->GetMethodID(type, "clear", "()V"));
    jmethodID set = env->GetMethodID(type, "setAxisValue", "(IF)V");
    for (int axis = 0; axis < AxisCount; ++axis) {
        const jfloat value = Axis(env, cls, address, axis, pointer, history);
        if (value != 0)
            env->CallVoidMethod(output, set, axis, value);
    }
    env->DeleteLocalRef(type);
}
void Properties(JNIEnv* env, jclass, jlong address, jint pointer, jobject output) {
    const auto& props = Event(address).samples.back().pointers.at(pointer);
    jclass type = env->GetObjectClass(output);
    env->SetIntField(output, env->GetFieldID(type, "id", "I"), props.id);
    env->SetIntField(output, env->GetFieldID(type, "toolType", "I"), props.tool);
    env->DeleteLocalRef(type);
}
void Offset(jlong address, jfloat x, jfloat y) {
    auto& event = Event(address);
    event.xOffset += x;
    event.yOffset += y;
}
void Scale(jlong address, jfloat scale) {
    auto& event = Event(address);
    event.xOffset *= scale;
    event.yOffset *= scale;
    event.xPrecision *= scale;
    event.yPrecision *= scale;
    for (auto& sample : event.samples)
        for (auto& pointer : sample.pointers) {
            for (int axis : {0, 1, 4, 5, 6, 7}) pointer.axes[axis] *= scale;
        }
}
void Cursor(jlong address, jfloat x, jfloat y) {
    Event(address).cursorX = x;
    Event(address).cursorY = y;
}
jboolean IsTouch(jlong address) {
    switch (Event(address).action & 255) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6:
            return JNI_TRUE;
        default:
            return JNI_FALSE;
    }
}
void Transform(JNIEnv* env, jclass, jlong address, jobject matrix) {
    auto& event = Event(address);
    jclass type = env->GetObjectClass(matrix);
    jfieldID field = env->GetFieldID(type, "native_instance", "J");
    if (env->ExceptionCheck())
        return;
    auto* transform = reinterpret_cast<OH_Drawing_Matrix*>(env->GetLongField(matrix, field));
    for (auto& sample : event.samples)
        for (auto& pointer : sample.pointers) {
            OH_Drawing_Point2D input{pointer.axes[0] + event.xOffset, pointer.axes[1] + event.yOffset},
                output{};
            OH_Drawing_MatrixMapPoints(transform, &input, &output, 1);
            pointer.axes[0] = output.x;
            pointer.axes[1] = output.y;
        }
    event.xOffset = event.yOffset = 0;
    env->DeleteLocalRef(type);
}

// Window input arrives on the guest Handler through GuestTouchInput. A local
// receiver binds that delivery to ViewRootImpl's lifetime, without a Binder fd.
struct LocalReceiver {
    jweak owner;
    jobject channel;
};
std::mutex receiverMutex;
std::unordered_map<jlong, LocalReceiver> receivers;
std::atomic<jlong> nextReceiver{1};

jlong InitReceiver(JNIEnv* env, jclass, jobject reference, jobject channel, jobject queue)
{
    if (!reference || !channel || !queue) return 0;
    jclass type = env->FindClass("java/lang/ref/Reference");
    jmethodID get = env->GetMethodID(type, "get", "()Ljava/lang/Object;");
    jobject receiver = env->CallObjectMethod(reference, get);
    if (!receiver || env->ExceptionCheck()) return 0;
    jweak owner = env->NewWeakGlobalRef(receiver);
    if (!owner) return 0;
    jobject input = env->NewGlobalRef(channel);
    if (!input) {
        env->DeleteWeakGlobalRef(owner);
        return 0;
    }
    const jlong id = nextReceiver++;
    std::lock_guard<std::mutex> lock(receiverMutex);
    receivers.emplace(id, LocalReceiver{owner, input});
    return id;
}

void DisposeReceiver(JNIEnv* env, jclass, jlong handle)
{
    std::lock_guard<std::mutex> lock(receiverMutex);
    auto found = receivers.find(handle);
    if (found == receivers.end()) return;
    env->DeleteWeakGlobalRef(found->second.owner);
    env->DeleteGlobalRef(found->second.channel);
    receivers.erase(found);
}

void DisposeChannel(JNIEnv* env, jobject channel, jboolean)
{
    std::lock_guard<std::mutex> lock(receiverMutex);
    for (auto it = receivers.begin(); it != receivers.end();) {
        if (!env->IsSameObject(channel, it->second.channel)) {
            ++it;
            continue;
        }
        env->DeleteWeakGlobalRef(it->second.owner);
        env->DeleteGlobalRef(it->second.channel);
        it = receivers.erase(it);
    }
}

jboolean ConsumeBatchedEvents(JNIEnv*, jclass, jlong, jlong)
{
    // Host events are dispatched immediately on the main Looper, never batched.
    return JNI_FALSE;
}

// Keep raw coordinates so a scrolling parent changing the local origin cannot add speed.
struct MotionFit {
    struct Point { jlong time; double x, y; };
    std::vector<Point> points;
    float vx = 0, vy = 0;

    void append(jlong time, const PointerSample& p) {
        if (!points.empty() && (time < points.back().time || time - points.back().time > 40000000))
            points.clear();
        if (!points.empty() && points.back().time == time) points.pop_back();
        while (!points.empty() && (points.size() >= 20 || time - points.front().time > 100000000))
            points.erase(points.begin());
        points.push_back({time, p.axes[0], p.axes[1]});
    }

    // Fit a line over the recent samples. Time zero is the last observation.
    struct Estimate {
        float x[2]{}, y[2]{};
        int degree = 0;
        float confidence = 1;
    };
    Estimate fit() const {
        Estimate result;
        if (points.empty()) return result;
        const Point& last = points.back();
        double t = 0, x = 0, y = 0;
        for (const Point& point : points) {
            t += (point.time - last.time) * 1e-9;
            x += point.x;
            y += point.y;
        }
        t /= points.size();
        x /= points.size();
        y /= points.size();
        double tt = 0, tx = 0, ty = 0, xx = 0, yy = 0;
        for (const Point& point : points) {
            double dt = (point.time - last.time) * 1e-9 - t;
            tt += dt * dt;
            tx += dt * (point.x - x);
            ty += dt * (point.y - y);
            xx += (point.x - x) * (point.x - x);
            yy += (point.y - y) * (point.y - y);
        }
        if (tt > 0) {
            result.degree = 1;
            result.x[1] = tx / tt;
            result.y[1] = ty / tt;
            auto quality = [tt](double s, double v) { return v > 0 ? std::min(1., s*s / (tt*v)) : 1.; };
            result.confidence = quality(tx, xx) * quality(ty, yy);
        }
        result.x[0] = x - t * result.x[1];
        result.y[0] = y - t * result.y[1];
        return result;
    }
};

struct VelocityState {
    std::unordered_map<int, MotionFit> pointers;
    int active = -1;
    MotionFit* lookup(int id) {
        auto it = pointers.find(id == -1 ? active : id);
        return it == pointers.end() ? nullptr : &it->second;
    }
};

jlong NewVelocity(JNIEnv*, jclass, jstring) { return reinterpret_cast<jlong>(new VelocityState()); }
void FreeVelocity(JNIEnv*, jclass, jlong ptr) { delete reinterpret_cast<VelocityState*>(ptr); }
void ClearVelocity(JNIEnv*, jclass, jlong ptr) { *reinterpret_cast<VelocityState*>(ptr) = {}; }

void AddVelocity(JNIEnv* env, jclass type, jlong ptr, jobject motion) {
    auto field = env->GetFieldID(env->GetObjectClass(motion), "mNativePtr", "J");
    if (!field) return;
    auto address = env->GetLongField(motion, field);
    if (!address) return;
    const auto& event = Event(address);
    auto& state = *reinterpret_cast<VelocityState*>(ptr);
    const int action = event.action & 255;
    if (action == 0 || action == 3 || action == 9) ClearVelocity(env, type, ptr);
    if (event.samples.empty() || event.samples.back().pointers.empty()) return;
    // Release events carry a stationary copy of the last point. Keep the drag's velocity for fling.
    if (action == 1 || action == 6) {
        const int lifted = (event.action >> 8) & 255;
        const auto& pointers = event.samples.back().pointers;
        if (lifted < pointers.size() && pointers[lifted].id == state.active && pointers.size() > 1)
            state.active = pointers[lifted == 0 ? 1 : 0].id;
        return;
    }
    if (action != 0 && action != 2 && action != 5 && action != 7 && action != 9) return;
    if (action == 5) {
        const size_t index = (event.action >> 8) & 255;
        const auto& pointers = event.samples.back().pointers;
        if (index < pointers.size()) state.pointers.erase(pointers[index].id);
    }
    if (state.active < 0) state.active = event.samples.back().pointers.front().id;
    for (const auto& sample : event.samples)
        for (const auto& point : sample.pointers)
            state.pointers[point.id].append(sample.time, point);
}

void ComputeVelocity(JNIEnv*, jclass, jlong ptr, jint units, jfloat maximum) {
    for (auto& pair : reinterpret_cast<VelocityState*>(ptr)->pointers) {
        auto& motion = pair.second;
        auto fit = motion.fit();
        motion.vx = std::clamp(fit.x[1] * (units / 1000.f), -maximum, maximum);
        motion.vy = std::clamp(fit.y[1] * (units / 1000.f), -maximum, maximum);
    }
}

template <bool X>
jfloat Velocity(JNIEnv*, jclass, jlong ptr, jint id) {
    auto* motion = reinterpret_cast<VelocityState*>(ptr)->lookup(id);
    if (!motion) return 0;
    return X ? motion->vx : motion->vy;
}

jboolean Estimator(JNIEnv* env, jclass, jlong ptr, jint id, jobject out) {
    auto* motion = reinterpret_cast<VelocityState*>(ptr)->lookup(id);
    if (!motion || motion->points.empty()) return JNI_FALSE;
    const auto fit = motion->fit();
    jclass type = env->GetObjectClass(out);
    auto copy = [&](const char* name, const float* values) {
        auto field = env->GetFieldID(type, name, "[F");
        if (!field) return;
        auto a = static_cast<jfloatArray>(env->GetObjectField(out, field));
        env->SetFloatArrayRegion(a, 0, 2, values);
    };
    copy("xCoeff", fit.x);
    copy("yCoeff", fit.y);
    env->SetIntField(out, env->GetFieldID(type, "degree", "I"), fit.degree);
    env->SetFloatField(out, env->GetFieldID(type, "confidence", "F"), fit.confidence);
    return !env->ExceptionCheck();
}

// Until a sensor stream is bridged, expose an empty hardware inventory.
// Android clients can still query SensorManager and handle absent sensors.
struct SensorInventory {
    static void Init(JNIEnv*, jclass) {}
    static jlong Create(JNIEnv*, jclass, jstring) {
        static SensorInventory inventory;
        return reinterpret_cast<jlong>(&inventory);
    }
    static jboolean GetSensor(JNIEnv*, jclass, jlong, jobject, jint) { return JNI_FALSE; }
    static void GetDynamicSensors(JNIEnv*, jclass, jlong, jobject) {}
    static jboolean InjectionEnabled(JNIEnv*, jclass, jlong) { return JNI_FALSE; }
};

#define METHOD(name, sig, fn) \
    { const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn) }
#define GET(name, type, sig, field) METHOD(name, "(J)" sig, (Get<type, &Touch::field>))
#define SET(name, type, sig, field) METHOD(name, "(J" sig ")V", (Set<type, &Touch::field>))
}  // namespace

bool RegisterGuestMotionEvents(JNIEnv* env) {
    const JNINativeMethod sensors[] = {
        METHOD("nativeClassInit", "()V", SensorInventory::Init),
        METHOD("nativeCreate", "(Ljava/lang/String;)J", SensorInventory::Create),
        METHOD("nativeGetSensorAtIndex", "(JLandroid/hardware/Sensor;I)Z", SensorInventory::GetSensor),
        METHOD("nativeGetDynamicSensors", "(JLjava/util/List;)V", SensorInventory::GetDynamicSensors),
        METHOD("nativeIsDataInjectionEnabled", "(J)Z", SensorInventory::InjectionEnabled),
    };
    jclass manager = env->FindClass("android/hardware/SystemSensorManager");
    if (!manager) return false;
    const jint registered = env->RegisterNatives(manager, sensors, sizeof(sensors) / sizeof(sensors[0]));
    env->DeleteLocalRef(manager);
    if (registered != JNI_OK || env->ExceptionCheck()) return false;

    const JNINativeMethod velocityMethods[] = {
        METHOD("nativeInitialize", "(Ljava/lang/String;)J", NewVelocity),
        METHOD("nativeDispose", "(J)V", FreeVelocity),
        METHOD("nativeClear", "(J)V", ClearVelocity),
        METHOD("nativeAddMovement", "(JLandroid/view/MotionEvent;)V", AddVelocity),
        METHOD("nativeComputeCurrentVelocity", "(JIF)V", ComputeVelocity),
        METHOD("nativeGetXVelocity", "(JI)F", Velocity<true>),
        METHOD("nativeGetYVelocity", "(JI)F", Velocity<false>),
        METHOD("nativeGetEstimator", "(JILandroid/view/VelocityTracker$Estimator;)Z", Estimator),
    };
    jclass tracker = env->FindClass("android/view/VelocityTracker");
    if (!tracker || env->RegisterNatives(tracker, velocityMethods,
            sizeof(velocityMethods) / sizeof(velocityMethods[0])) != JNI_OK) return false;
    env->DeleteLocalRef(tracker);
    const JNINativeMethod receiverMethods[] = {
        METHOD("nativeInit", "(Ljava/lang/ref/WeakReference;Landroid/view/InputChannel;Landroid/os/MessageQueue;)J",
               InitReceiver),
        METHOD("nativeDispose", "(J)V", DisposeReceiver),
        METHOD("nativeConsumeBatchedInputEvents", "(JJ)Z", ConsumeBatchedEvents),
    };
    const JNINativeMethod channelMethods[] = {METHOD("nativeDispose", "(Z)V", DisposeChannel)};
    jclass receiver = env->FindClass("android/view/InputEventReceiver");
    if (!receiver || env->RegisterNatives(receiver, receiverMethods, 3) != JNI_OK) return false;
    env->DeleteLocalRef(receiver);
    jclass channel = env->FindClass("android/view/InputChannel");
    if (!channel || env->RegisterNatives(channel, channelMethods, 1) != JNI_OK) return false;
    env->DeleteLocalRef(channel);
    const JNINativeMethod methods[] = {
        METHOD("nativeInitialize",
               "(JIIIIIIIIIFFFFJJI[Landroid/view/MotionEvent$PointerProperties;[Landroid/view/"
               "MotionEvent$PointerCoords;)J",
               Initialize),
        METHOD("nativeDispose", "(J)V", Dispose),
        METHOD("nativeCopy", "(JJZ)J", Copy),
        METHOD("nativeAddBatch", "(JJ[Landroid/view/MotionEvent$PointerCoords;I)V", AddBatch),
        GET("nativeGetId", jint, "I", id),
        GET("nativeGetDeviceId", jint, "I", device),
        GET("nativeGetSource", jint, "I", source),
        SET("nativeSetSource", jint, "I", source),
        GET("nativeGetDisplayId", jint, "I", display),
        SET("nativeSetDisplayId", jint, "I", display),
        GET("nativeGetAction", jint, "I", action),
        SET("nativeSetAction", jint, "I", action),
        GET("nativeGetFlags", jint, "I", flags),
        SET("nativeSetFlags", jint, "I", flags),
        GET("nativeGetEdgeFlags", jint, "I", edge),
        SET("nativeSetEdgeFlags", jint, "I", edge),
        GET("nativeGetMetaState", jint, "I", meta),
        GET("nativeGetButtonState", jint, "I", buttons),
        SET("nativeSetButtonState", jint, "I", buttons),
        GET("nativeGetClassification", jint, "I", classification),
        GET("nativeGetActionButton", jint, "I", actionButton),
        SET("nativeSetActionButton", jint, "I", actionButton),
        GET("nativeGetDownTimeNanos", jlong, "J", down),
        SET("nativeSetDownTimeNanos", jlong, "J", down),
        GET("nativeGetXOffset", jfloat, "F", xOffset),
        GET("nativeGetYOffset", jfloat, "F", yOffset),
        GET("nativeGetXPrecision", jfloat, "F", xPrecision),
        GET("nativeGetYPrecision", jfloat, "F", yPrecision),
        GET("nativeGetXCursorPosition", jfloat, "F", cursorX),
        GET("nativeGetYCursorPosition", jfloat, "F", cursorY),
        METHOD("nativeSetCursorPosition", "(JFF)V", Cursor),
        METHOD("nativeGetPointerCount", "(J)I", Count),
        METHOD("nativeGetHistorySize", "(J)I", HistorySize),
        METHOD("nativeGetEventTimeNanos", "(JI)J", Time),
        METHOD("nativeGetPointerId", "(JI)I", PointerId),
        METHOD("nativeGetToolType", "(JI)I", ToolType),
        METHOD("nativeFindPointerIndex", "(JI)I", FindPointer),
        METHOD("nativeGetAxisValue", "(JIII)F", Axis),
        METHOD("nativeGetRawAxisValue", "(JIII)F", RawAxis),
        METHOD("nativeGetPointerCoords", "(JIILandroid/view/MotionEvent$PointerCoords;)V", Coordinates),
        METHOD("nativeGetPointerProperties", "(JILandroid/view/MotionEvent$PointerProperties;)V", Properties),
        METHOD("nativeOffsetLocation", "(JFF)V", Offset),
        METHOD("nativeScale", "(JF)V", Scale),
        METHOD("nativeIsTouchEvent", "(J)Z", IsTouch),
        METHOD("nativeTransform", "(JLandroid/graphics/Matrix;)V", Transform),
    };
    jclass type = env->FindClass("android/view/MotionEvent");
    if (!type)
        return false;
    const jint status = env->RegisterNatives(type, methods, sizeof(methods) / sizeof(methods[0]));
    env->DeleteLocalRef(type);
    return status == JNI_OK && !env->ExceptionCheck();
}
