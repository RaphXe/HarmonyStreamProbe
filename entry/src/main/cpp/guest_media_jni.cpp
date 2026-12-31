// Android 11 boot class JNI for hardware video discovery and decoder lifetime.
#include "jni.h"
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_avformat.h>
#include <cstdio>
#include <new>
#include <strings.h>
#include <cstring>
#include <string>
#include <vector>

namespace {
struct Video {
    const char* mime;
    OH_AVCapability* cap;
    std::string name;
    bool hevc;
};

const std::vector<Video>& Decoders() {
    static const auto list = [] {
        std::vector<Video> entries;
        for (const char* mime : {"video/avc", "video/hevc"}) {
            auto* cap = OH_AVCodec_GetCapabilityByCategory(mime, false, HARDWARE);
            if (!cap || !OH_AVCapability_IsHardware(cap)) continue;
            auto* name = OH_AVCapability_GetName(cap);
            if (name && *name) entries.push_back({mime, cap, name, !strcmp(mime, "video/hevc")});
        }
        return entries;
    }();
    return list;
}

const Video* At(JNIEnv* env, jint index) {
    if (index < 0 || static_cast<size_t>(index) >= Decoders().size()) {
        env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "Invalid codec index");
        return nullptr;
    }
    return &Decoders()[index];
}

int Lookup(JNIEnv* env, jstring input, bool mime) {
    if (!input) return -1;
    const char* value = env->GetStringUTFChars(input, nullptr);
    if (!value) return -1;
    int index = -1;
    for (size_t i = 0; i < Decoders().size(); ++i) {
        const auto& video = Decoders()[i];
        if (mime ? !strcasecmp(video.mime, value) : video.name == value) {
            index = static_cast<int>(i);
            break;
        }
    }
    env->ReleaseStringUTFChars(input, value);
    return index;
}

jobject Map(JNIEnv* env) {
    auto type = env->FindClass("java/util/HashMap");
    return env->NewObject(type, env->GetMethodID(type, "<init>", "()V"));
}

void Put(JNIEnv* env, jobject map, const char* key, jobject value) {
    if (env->ExceptionCheck()) return;
    auto type = env->GetObjectClass(map);
    auto put = env->GetMethodID(type, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    env->CallObjectMethod(map, put, env->NewStringUTF(key), value);
    env->DeleteLocalRef(type);
}

void PutInt(JNIEnv* env, jobject map, const char* key, int value) {
    auto type = env->FindClass("java/lang/Integer");
    Put(env, map, key, env->CallStaticObjectMethod(type, env->GetStaticMethodID(type, "valueOf", "(I)Ljava/lang/Integer;"), value));
}

std::string Range(OH_AVRange range) {
    return std::to_string(range.minVal) + "-" + std::to_string(range.maxVal);
}

jobject Details(JNIEnv* env, OH_AVCapability* cap) {
    jobject info = Map(env);
    OH_AVRange width{}, height{}, rate{};
    int32_t x = 0, y = 0;
    if (OH_AVCapability_GetVideoWidthRange(cap, &width) == AV_ERR_OK &&
        OH_AVCapability_GetVideoHeightRange(cap, &height) == AV_ERR_OK) {
        auto sizes = std::to_string(width.minVal) + "x" + std::to_string(height.minVal) + "-" +
                     std::to_string(width.maxVal) + "x" + std::to_string(height.maxVal);
        Put(env, info, "size-range", env->NewStringUTF(sizes.c_str()));
    }
    if (OH_AVCapability_GetVideoWidthAlignment(cap, &x) == AV_ERR_OK &&
        OH_AVCapability_GetVideoHeightAlignment(cap, &y) == AV_ERR_OK && x > 0 && y > 0) {
        auto alignment = std::to_string(x) + "x" + std::to_string(y);
        Put(env, info, "alignment", env->NewStringUTF(alignment.c_str()));
    }
    if (OH_AVCapability_GetVideoFrameRateRange(cap, &rate) == AV_ERR_OK)
        Put(env, info, "frame-rate-range", env->NewStringUTF(Range(rate).c_str()));
    int count = OH_AVCapability_GetMaxSupportedInstances(cap);
    if (count > 0) Put(env, info, "max-concurrent-instances", env->NewStringUTF(std::to_string(count).c_str()));
    if (OH_AVCapability_IsFeatureSupported(cap, VIDEO_LOW_LATENCY))
        PutInt(env, info, "feature-low-latency", 0);
    return info;
}

jintArray Colors(JNIEnv* env, OH_AVCapability* cap) {
    // Surface output is available independently of byte buffer formats.
    std::vector<jint> colors{0x7f000789};
    const int32_t* formats = nullptr;
    uint32_t count = 0;
    if (OH_AVCapability_GetVideoSupportedPixelFormats(cap, &formats, &count) == AV_ERR_OK) {
        for (uint32_t i = 0; i < count; ++i) {
            if (formats[i] == AV_PIXEL_FORMAT_YUVI420) colors.push_back(19);
            if (formats[i] == AV_PIXEL_FORMAT_NV12) colors.push_back(21);
        }
    }
    if (colors.size() > 1) colors.push_back(0x7f420888);
    auto values = env->NewIntArray(colors.size());
    if (values) env->SetIntArrayRegion(values, 0, colors.size(), colors.data());
    return values;
}

int Profile(bool hevc, int profile) {
    if (hevc) {
        switch (profile) {
            case HEVC_PROFILE_MAIN: return 1;
            case HEVC_PROFILE_MAIN_10: return 2;
            case HEVC_PROFILE_MAIN_STILL: return 4;
            case HEVC_PROFILE_MAIN_10_HDR10: return 0x1000;
            case HEVC_PROFILE_MAIN_10_HDR10_PLUS: return 0x2000;
            default: return 0;
        }
    }
    switch (profile) {
        case AVC_PROFILE_BASELINE: return 1;
        case AVC_PROFILE_MAIN: return 2;
        case AVC_PROFILE_HIGH: return 8;
        default: return 0;
    }
}

jobjectArray Profiles(JNIEnv* env, const Video& video) {
    std::vector<std::pair<int, int>> pairs;
    const int32_t* profiles = nullptr;
    uint32_t count = 0;
    if (OH_AVCapability_GetSupportedProfiles(video.cap, &profiles, &count) == AV_ERR_OK) {
        // Snapshot before the next capability query, which owns its returned storage.
        std::vector<int32_t> ids(profiles, profiles + count);
        for (auto id : ids) {
            int profile = Profile(video.hevc, id);
            const int32_t* levels = nullptr;
            uint32_t n = 0;
            if (!profile || OH_AVCapability_GetSupportedLevelsForProfile(video.cap, id, &levels, &n) != AV_ERR_OK) continue;
            for (uint32_t j = 0; j < n; ++j) {
                int level = levels[j];
                if (level < 0 || level > (video.hevc ? HEVC_LEVEL_62 : AVC_LEVEL_62)) continue;
                // Android HEVC interleaves Main and High tiers. OH reports no tier.
                pairs.emplace_back(profile, 1 << (video.hevc ? 2 * level : level));
            }
        }
    }
    auto type = env->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
    auto ctor = env->GetMethodID(type, "<init>", "()V");
    auto profile = env->GetFieldID(type, "profile", "I");
    auto level = env->GetFieldID(type, "level", "I");
    auto array = env->NewObjectArray(pairs.size(), type, nullptr);
    for (size_t i = 0; i < pairs.size(); ++i) {
        auto item = env->NewObject(type, ctor);
        if (!item) return nullptr;
        env->SetIntField(item, profile, pairs[i].first);
        env->SetIntField(item, level, pairs[i].second);
        env->SetObjectArrayElement(array, i, item);
        env->DeleteLocalRef(item);
    }
    return array;
}
struct Instance {
    OH_AVCodec* codec;
    const Video* video;
};
} // namespace

extern "C" {
JNIEXPORT void Java_android_media_MediaCodecList_native_1init(JNIEnv*, jclass) {}
JNIEXPORT jint Java_android_media_MediaCodecList_native_1getCodecCount(JNIEnv*, jclass) {
    std::puts("CLOUD: VIDEO_LIST_QUERY");
    return Decoders().size();
}
JNIEXPORT jobject Java_android_media_MediaCodecList_native_1getGlobalSettings(JNIEnv* env, jclass) {
    return Map(env);
}
JNIEXPORT jint Java_android_media_MediaCodecList_findCodecByName(JNIEnv* env, jclass, jstring name) {
    return Lookup(env, name, false);
}
JNIEXPORT jint Java_android_media_MediaCodecList_getAttributes(JNIEnv* env, jclass, jint index) {
    // MediaCodecInfo.FLAG_IS_HARDWARE_ACCELERATED
    return At(env, index) ? 8 : 0;
}
JNIEXPORT jstring Java_android_media_MediaCodecList_getCodecName(JNIEnv* env, jclass, jint index) {
    auto* video = At(env, index);
    return video ? env->NewStringUTF(video->name.c_str()) : nullptr;
}
JNIEXPORT jstring Java_android_media_MediaCodecList_getCanonicalName(JNIEnv* env, jclass type, jint index) {
    return Java_android_media_MediaCodecList_getCodecName(env, type, index);
}
JNIEXPORT jobjectArray Java_android_media_MediaCodecList_getSupportedTypes(JNIEnv* env, jclass, jint index) {
    auto* video = At(env, index);
    if (!video) return nullptr;
    return env->NewObjectArray(1, env->FindClass("java/lang/String"), env->NewStringUTF(video->mime));
}
JNIEXPORT jobject Java_android_media_MediaCodecList_getCodecCapabilities(JNIEnv* env, jclass, jint index, jstring mime) {
    auto* video = At(env, index);
    if (!video) return nullptr;
    if (Lookup(env, mime, true) != index) {
        if (!env->ExceptionCheck()) env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "Unsupported type");
        return nullptr;
    }
    auto type = env->FindClass("android/media/MediaCodecInfo$CodecCapabilities");
    if (!type) return nullptr;
    auto ctor = env->GetMethodID(type, "<init>",
        "([Landroid/media/MediaCodecInfo$CodecProfileLevel;[IZLjava/util/Map;Ljava/util/Map;)V");
    if (!ctor) return nullptr;
    auto defaults = Map(env);
    Put(env, defaults, "mime", mime);
    auto profiles = Profiles(env, *video);
    if (env->ExceptionCheck()) return nullptr;
    auto colors = Colors(env, video->cap);
    auto info = Details(env, video->cap);
    if (env->ExceptionCheck()) return nullptr;
    return env->NewObject(type, ctor, profiles, colors, JNI_FALSE, defaults, info);
}

JNIEXPORT void Java_android_media_MediaCodec_native_1init(JNIEnv*, jclass) {}
JNIEXPORT void Java_android_media_MediaCodec_native_1setup(JNIEnv* env, jobject self, jstring name,
                                                           jboolean byType, jboolean encoder) {
    int index = Lookup(env, name, byType);
    if (env->ExceptionCheck()) return;
    if (index < 0 || encoder) {
        env->ThrowNew(env->FindClass("java/io/IOException"), "Unsupported video decoder");
        return;
    }
    auto context = env->GetFieldID(env->GetObjectClass(self), "mNativeContext", "J");
    if (!context) return;
    auto* decoder = OH_VideoDecoder_CreateByName(Decoders()[index].name.c_str());
    std::puts(decoder ? "CLOUD: JAVA_DECODER_CREATED" : "CLOUD: JAVA_DECODER_FAILED");
    if (!decoder) {
        env->ThrowNew(env->FindClass("java/io/IOException"), "Video decoder creation failed");
        return;
    }
    auto* instance = new (std::nothrow) Instance{decoder, &Decoders()[index]};
    if (!instance) {
        OH_VideoDecoder_Destroy(decoder);
        env->ThrowNew(env->FindClass("java/lang/OutOfMemoryError"), "Video decoder allocation failed");
        return;
    }
    env->SetLongField(self, context, reinterpret_cast<jlong>(instance));
}
JNIEXPORT jstring Java_android_media_MediaCodec_getCanonicalName(JNIEnv* env, jobject self) {
    auto context = env->GetFieldID(env->GetObjectClass(self), "mNativeContext", "J");
    if (!context) return nullptr;
    env->MonitorEnter(self);
    auto* instance = reinterpret_cast<Instance*>(env->GetLongField(self, context));
    auto* video = instance ? instance->video : nullptr;
    env->MonitorExit(self);
    if (!video) {
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "Released codec");
        return nullptr;
    }
    return env->NewStringUTF(video->name.c_str());
}
JNIEXPORT void Java_android_media_MediaCodec_native_1release(JNIEnv* env, jobject self) {
    auto context = env->GetFieldID(env->GetObjectClass(self), "mNativeContext", "J");
    if (!context) return;
    env->MonitorEnter(self);
    auto* decoder = reinterpret_cast<Instance*>(env->GetLongField(self, context));
    env->SetLongField(self, context, 0);
    env->MonitorExit(self);
    if (decoder) {
        OH_VideoDecoder_Destroy(decoder->codec);
        delete decoder;
    }
}
JNIEXPORT void Java_android_media_MediaCodec_native_1finalize(JNIEnv* env, jobject self) {
    Java_android_media_MediaCodec_native_1release(env, self);
}
}
