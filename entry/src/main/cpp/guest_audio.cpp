#include "jni.h"
#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>
#include <cstdio>
#include <cstdint>

namespace {
struct OutputProfile {
    int32_t rate = 0;
    int32_t frames = 0;
};

// Query a prepared output stream once per guest. Never start playback or capture.
OutputProfile QueryPrimaryOutput()
{
    OH_AudioStreamBuilder* builder = nullptr;
    if (OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_RENDERER) != AUDIOSTREAM_SUCCESS)
        return {};
    OH_AudioRenderer* renderer = nullptr;
    auto unused = [](OH_AudioRenderer*, void*, void*, int32_t) {
        return AUDIO_DATA_CALLBACK_RESULT_INVALID;
    };
    auto status = OH_AudioStreamBuilder_SetRendererWriteDataCallback(builder, unused, nullptr);
    if (status == AUDIOSTREAM_SUCCESS)
        status = OH_AudioStreamBuilder_GenerateRenderer(builder, &renderer);
    OH_AudioStreamBuilder_Destroy(builder);
    if (status != AUDIOSTREAM_SUCCESS || !renderer) return {};
    OutputProfile info;
    const auto rate = OH_AudioRenderer_GetSamplingRate(renderer, &info.rate);
    const auto frames = OH_AudioRenderer_GetFrameSizeInCallback(renderer, &info.frames);
    OH_AudioRenderer_Release(renderer);
    if (rate != AUDIOSTREAM_SUCCESS || frames != AUDIOSTREAM_SUCCESS || info.rate <= 0 || info.frames <= 0)
        return {};
    std::puts("CLOUD: AUDIO_OUTPUT_QUERIED");
    return info;
}

const OutputProfile& Output()
{
    static const OutputProfile info = QueryPrimaryOutput();
    return info;
}

// Android 11 checks its eight-channel constant in AudioSystem.<clinit>.
constexpr jint kChannelLimit = 8;
jint ChannelLimit(JNIEnv*, jclass) { return kChannelLimit; }
jint OutputRate(JNIEnv*, jclass) { return Output().rate; }
jint OutputFrames(JNIEnv*, jclass) { return Output().frames; }

// Android returns a byte count. WebRTC converts this to frames, so round the
// resampled period up before multiplying by the size of a complete PCM frame.
// The guest uses two periods for both directions and only queries the renderer.
jint MinimumPcmBytes(jint rate, jint channels, jint encoding)
{
    if (rate < 4000 || rate > 192000 || channels < 1 || channels > kChannelLimit)
        return 0;
    int bytes;
    switch (encoding) {
        case 2: bytes = 2; break; // ENCODING_PCM_16BIT
        case 3: bytes = 1; break; // ENCODING_PCM_8BIT
        case 4: bytes = 4; break; // ENCODING_PCM_FLOAT
        default: return 0;
    }
    const auto& output = Output();
    if (output.rate <= 0 || output.frames <= 0) return 0;
    const int64_t period = (int64_t(output.frames) * rate + output.rate - 1) / output.rate;
    const int64_t size = 2 * period * channels * bytes;
    return size <= INT32_MAX ? static_cast<jint>(size) : 0;
}

jint TrackMinimum(JNIEnv*, jclass, jint rate, jint channels, jint encoding)
{
    const jint bytes = MinimumPcmBytes(rate, channels, encoding);
    if (bytes > 0) std::puts("CLOUD: AUDIO_TRACK_MIN_PASS");
    return bytes;
}

jint RecordMinimum(JNIEnv*, jclass, jint rate, jint channels, jint encoding)
{
    const jint bytes = MinimumPcmBytes(rate, channels, encoding);
    if (bytes > 0) std::puts("CLOUD: AUDIO_RECORD_MIN_PASS");
    return bytes;
}

jint NativeStreamRate(JNIEnv*, jclass, jint) { return Output().rate; }

template<size_t N>
bool RegisterAudioClass(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[N])
{
    jclass klass = env->FindClass(name);
    if (!klass) return false;
    const jint result = env->RegisterNatives(klass, methods, N);
    env->DeleteLocalRef(klass);
    return result == JNI_OK && !env->ExceptionCheck();
}

}

bool RegisterGuestAudio(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"native_get_FCC_8", "()I", reinterpret_cast<void*>(ChannelLimit)},
        {"getPrimaryOutputSamplingRate", "()I", reinterpret_cast<void*>(OutputRate)},
        {"getPrimaryOutputFrameCount", "()I", reinterpret_cast<void*>(OutputFrames)},
    };
    const JNINativeMethod track[] = {
        {"native_get_min_buff_size", "(III)I", reinterpret_cast<void*>(TrackMinimum)},
        {"native_get_output_sample_rate", "(I)I", reinterpret_cast<void*>(NativeStreamRate)},
    };
    const JNINativeMethod record[] = {
        {"native_get_min_buff_size", "(III)I", reinterpret_cast<void*>(RecordMinimum)},
    };
    return RegisterAudioClass(env, "android/media/AudioSystem", methods) &&
           RegisterAudioClass(env, "android/media/AudioTrack", track) &&
           RegisterAudioClass(env, "android/media/AudioRecord", record);
}
