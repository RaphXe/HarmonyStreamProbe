// Synchronous Android NDK video ABI used by the guest streaming receiver.
// Bind to the OHOS codec service. No network I/O or account data enters this bridge.
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avformat.h>
#include <native_window/external_window.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <climits>
#include <utility>
#include <new>
#include <chrono>
#include "guest_window.h"
#include <hilog/log.h>
#include <unistd.h>

namespace {
constexpr int32_t Invalid = -10004;
constexpr int32_t Failure = -10000;
constexpr int32_t Unsupported = -1010;
constexpr int32_t TryAgain = -1;
constexpr int32_t FormatChanged = -2;
struct Decoder {
    OH_AVCodec* codec;
    OHNativeWindow* surface;
    OHNativeWindow* redirectedFrom = nullptr;
    std::atomic<uint64_t> submittedFrames{0};
    // Aggregate only successful decoder submissions, including long intervals.
    std::chrono::steady_clock::time_point start{}, last{};
    unsigned intervals = 0, slow = 0;

    void countOutput() {
        const auto now = std::chrono::steady_clock::now();
        if (!submittedFrames.load()) {
            start = last = now;
            return;
        }
        if (now - last > std::chrono::milliseconds(25)) ++slow;
        last = now;
        ++intervals;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now-start).count();
        if (elapsed < 5000) return;
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "CloudVideo",
            "VIDEO_OUTPUT frames=%{public}u ms=%{public}lld over25=%{public}u",
            intervals, static_cast<long long>(elapsed), slow);
        intervals = slow = 0;
        start = now;
    }
};
struct BufferInfo {
    int32_t offset, size;
    int64_t timeUs;
    uint32_t flags;
};
static_assert(sizeof(BufferInfo) == 24 && sizeof(size_t) == 8);

int32_t Status(OH_AVErrCode error)
{
    if (error == AV_ERR_OK) return 0;
    if (error == AV_ERR_TRY_AGAIN_LATER || error == AV_ERR_TIMEOUT) return TryAgain;
    if (error == AV_ERR_STREAM_CHANGED) return FormatChanged;
    if (error == AV_ERR_INVALID_VAL) return Invalid;
    return Failure;
}

const char* FormatKey(const char* name)
{
    if (!std::strcmp(name, "mime")) return OH_MD_KEY_CODEC_MIME;
    if (!std::strcmp(name, "low-latency")) return OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY;
    return name;
}

OH_AVCodec* DecoderFor(const char* name)
{
    // Android component names only identify the intended codec on this device.
    // Choose a real hardware component by capability for those names.
    if (!std::strncmp(name, "OMX.", 4) || !std::strncmp(name, "c2.", 3)) {
        const char* mime = nullptr;
        if (strcasestr(name, "hevc") || strcasestr(name, "h265")) mime = "video/hevc";
        else if (strcasestr(name, "avc") || strcasestr(name, "h264")) mime = "video/avc";
        if (!mime) return nullptr;
        auto* capability = OH_AVCodec_GetCapabilityByCategory(mime, false, HARDWARE);
        if (!capability) return nullptr;
        name = OH_AVCapability_GetName(capability);
    }
    return name ? OH_VideoDecoder_CreateByName(name) : nullptr;
}

uint32_t ToHostFlags(uint32_t flags)
{
    uint32_t value = 0;
    if (flags & 1) value |= AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
    if (flags & 2) value |= AVCODEC_BUFFER_FLAGS_CODEC_DATA;
    if (flags & 4) value |= AVCODEC_BUFFER_FLAGS_EOS;
    if (flags & 8) value |= AVCODEC_BUFFER_FLAGS_INCOMPLETE_FRAME;
    return value;
}
uint32_t FromHostFlags(uint32_t flags)
{
    uint32_t result = 0;
    if (flags & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) result |= 1;
    if (flags & AVCODEC_BUFFER_FLAGS_CODEC_DATA) result |= 2;
    if (flags & AVCODEC_BUFFER_FLAGS_EOS) result |= 4;
    if (flags & AVCODEC_BUFFER_FLAGS_INCOMPLETE_FRAME) result |= 8;
    return result;
}
}

extern "C" {
const char* AMEDIAFORMAT_KEY_MIME = "mime";
const char* AMEDIAFORMAT_KEY_WIDTH = "width";
const char* AMEDIAFORMAT_KEY_HEIGHT = "height";
const char* AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";

OH_AVFormat* AMediaFormat_new() { std::puts("CLOUD: DECODER_FORMAT_BEGIN"); return OH_AVFormat_Create(); }
int32_t AMediaFormat_delete(OH_AVFormat* format)
{
    if (!format) return Invalid;
    OH_AVFormat_Destroy(format);
    return 0;
}
void AMediaFormat_setInt32(OH_AVFormat* format, const char* key, int32_t value)
{
    if (!format || !key) return;
    if (!std::strcmp(key, "color-format")) {
        // Android COLOR_FormatSurface is selected by SetSurface, not a byte buffer pixel format.
        if (value == 0x7F000789) return;
        if (value == 19) value = AV_PIXEL_FORMAT_YUVI420;
        else if (value == 21 || value == 0x7F420888) value = AV_PIXEL_FORMAT_NV12;
        else return;
        key = OH_MD_KEY_PIXEL_FORMAT;
    }
    OH_AVFormat_SetIntValue(format, FormatKey(key), value);
}
bool AMediaFormat_getInt32(OH_AVFormat* format, const char* key, int32_t* out)
{
    if (!format || !key || !out) return false;
    if (!std::strcmp(key, "color-format")) {
        int32_t pixel;
        if (!OH_AVFormat_GetIntValue(format, OH_MD_KEY_PIXEL_FORMAT, &pixel)) return false;
        if (pixel == AV_PIXEL_FORMAT_YUVI420) *out = 19;
        else if (pixel == AV_PIXEL_FORMAT_NV12) *out = 21;
        else return false;
        return true;
    }
    return OH_AVFormat_GetIntValue(format, FormatKey(key), out);
}
void AMediaFormat_setFloat(OH_AVFormat* f, const char* k, float value)
{
    if (!f || !k) return;
    if (!std::strcmp(k, "frame-rate")) OH_AVFormat_SetDoubleValue(f, OH_MD_KEY_FRAME_RATE, value);
    else OH_AVFormat_SetFloatValue(f, FormatKey(k), value);
}
void AMediaFormat_setString(OH_AVFormat* f, const char* k, const char* value)
{
    if (f && k && value) OH_AVFormat_SetStringValue(f, FormatKey(k), value);
}
const char* AMediaFormat_toString(OH_AVFormat* f)
{
    const char* value = f ? OH_AVFormat_DumpInfo(f) : nullptr;
    return value ? value : "";
}

Decoder* AMediaCodec_createCodecByName(const char* name)
{
    std::puts("CLOUD: DECODER_CREATE_BEGIN");
    auto* codec = name ? DecoderFor(name) : nullptr;
    std::puts(codec ? "CLOUD: SDK_DECODER_CREATED" : "CLOUD: SDK_DECODER_CREATE_FAILED");
    if (!codec) return nullptr;
    auto* wrapper = new(std::nothrow) Decoder{codec, nullptr};
    if (!wrapper) OH_VideoDecoder_Destroy(codec);
    return wrapper;
}

int32_t AMediaCodec_delete(Decoder* d)
{
    if (!d) return Invalid;
    if (d->submittedFrames.load() != 0) std::puts("CLOUD: SDK_DECODER_RENDER_SESSION_CLOSED");
    auto status = OH_VideoDecoder_Destroy(d->codec);
    if (d->redirectedFrom) {
        RedirectVideoOutput(d->redirectedFrom, false);
        OH_NativeWindow_NativeObjectUnreference(d->redirectedFrom);
    }
    if (d->surface) OH_NativeWindow_NativeObjectUnreference(d->surface);
    delete d;
    return Status(status);
}
int32_t AMediaCodec_setOutputSurface(Decoder* d, OHNativeWindow* surface)
{
    if (!d || !surface || OH_NativeWindow_NativeObjectReference(surface) != 0) return Invalid;
    std::puts("CLOUD: DIRECT_SELECT_BEGIN");
    auto* target = RedirectVideoOutput(surface, true);
    std::puts(target ? "CLOUD: DIRECT_SET_BEGIN" : "CLOUD: SOFTWARE_SET_BEGIN");
    auto status = OH_VideoDecoder_SetSurface(d->codec, target ? target : surface);
    std::puts("CLOUD: VIDEO_BIND_RETURN");
    if (target && status != AV_ERR_OK) {
        RedirectVideoOutput(surface, false);
        OH_NativeWindow_NativeObjectUnreference(target);
        target = nullptr;
        std::puts("CLOUD: DIRECT_SURFACE_FALLBACK");
        status = OH_VideoDecoder_SetSurface(d->codec, surface);
    }
    if (status == AV_ERR_OK) {
        if (d->redirectedFrom && d->redirectedFrom != surface) RedirectVideoOutput(d->redirectedFrom, false);
        if (d->redirectedFrom) OH_NativeWindow_NativeObjectUnreference(d->redirectedFrom);
        if (d->surface) OH_NativeWindow_NativeObjectUnreference(d->surface);
        d->surface = target ? target : surface;
        d->redirectedFrom = target ? surface : nullptr;
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "CloudVideo", "VIDEO_TARGET direct=%{public}d", int(target!=nullptr));
    } else {
        OH_NativeWindow_NativeObjectUnreference(surface);
    }
    return Status(status);
}
int32_t AMediaCodec_configure(Decoder* d, OH_AVFormat* input, OHNativeWindow* surface, void* crypto, uint32_t flags)
{
    if (!d || !input) return Invalid;
    if (crypto || flags) return Unsupported;
    if (!OH_AVFormat_SetIntValue(input, OH_MD_KEY_ENABLE_SYNC_MODE, 1)) return Failure;
    int32_t result = Status(OH_VideoDecoder_Configure(d->codec, input));
    if (!result && surface) result = AMediaCodec_setOutputSurface(d, surface);
    if (!result) result = Status(OH_VideoDecoder_Prepare(d->codec));
    std::puts(result ? "CLOUD: SDK_DECODER_CONFIG_FAILED" : "CLOUD: SDK_DECODER_PREPARED");
    return result;
}
int32_t AMediaCodec_start(Decoder* d)
{
    if (!d) return Invalid;
    int result = Status(OH_VideoDecoder_Start(d->codec));
    std::puts(result ? "CLOUD: SDK_DECODER_START_FAILED" : "CLOUD: SDK_DECODER_STARTED");
    return result;
}
int32_t AMediaCodec_stop(Decoder* d) { return d ? Status(OH_VideoDecoder_Stop(d->codec)) : Invalid; }
int32_t AMediaCodec_flush(Decoder* d)
{
    if (!d) return Invalid;
    auto status = OH_VideoDecoder_Flush(d->codec);
    return Status(status == AV_ERR_OK ? OH_VideoDecoder_Start(d->codec) : status);
}
OH_AVFormat* AMediaCodec_getOutputFormat(Decoder* d)
{
    return d ? OH_VideoDecoder_GetOutputDescription(d->codec) : nullptr;
}

ssize_t AMediaCodec_dequeueInputBuffer(Decoder* d, int64_t timeoutUs)
{
    if (!d) return Invalid;
    uint32_t index = 0;
    int status = Status(OH_VideoDecoder_QueryInputBuffer(d->codec, &index, timeoutUs));
    return status ? status : ssize_t(index);
}
uint8_t* AMediaCodec_getInputBuffer(Decoder* d, size_t index, size_t* size)
{
    if (size) *size = 0;
    if (!d || index > UINT32_MAX) return nullptr;
    auto* buffer = OH_VideoDecoder_GetInputBuffer(d->codec, index);
    int capacity = buffer ? OH_AVBuffer_GetCapacity(buffer) : -1;
    if (capacity < 0) return nullptr;
    if (size) *size = capacity;
    return OH_AVBuffer_GetAddr(buffer);
}
int32_t AMediaCodec_queueInputBuffer(Decoder* d, size_t index, off_t offset, size_t size, uint64_t pts, uint32_t flags)
{
    if (!d || index > UINT32_MAX || offset < 0 || offset > INT_MAX || size > INT_MAX) return Invalid;
    auto* buffer = OH_VideoDecoder_GetInputBuffer(d->codec, index);
    if (!buffer || int64_t(size) + offset > OH_AVBuffer_GetCapacity(buffer)) return Invalid;
    OH_AVCodecBufferAttr attr{static_cast<int64_t>(pts), int32_t(size), int32_t(offset), ToHostFlags(flags)};
    auto status = OH_AVBuffer_SetBufferAttr(buffer, &attr);
    return Status(status == AV_ERR_OK ? OH_VideoDecoder_PushInputBuffer(d->codec, index) : status);
}
ssize_t AMediaCodec_dequeueOutputBuffer(Decoder* d, BufferInfo* out, int64_t timeoutUs)
{
    if (!d || !out) return Invalid;
    uint32_t index = 0;
    int status = Status(OH_VideoDecoder_QueryOutputBuffer(d->codec, &index, timeoutUs));
    if (status) return status;
    auto* buffer = OH_VideoDecoder_GetOutputBuffer(d->codec, index);
    OH_AVCodecBufferAttr attr{};
    if (!buffer || OH_AVBuffer_GetBufferAttr(buffer, &attr) != AV_ERR_OK) {
        OH_VideoDecoder_FreeOutputBuffer(d->codec, index);
        return Failure;
    }
    *out = {attr.offset, attr.size, attr.pts, FromHostFlags(attr.flags)};
    return index;
}
int32_t AMediaCodec_releaseOutputBuffer(Decoder* d, size_t index, bool render)
{
    if (!d || index > UINT32_MAX) return Invalid;
    if (render && d->surface) {
        const int status = Status(OH_VideoDecoder_RenderOutputBuffer(d->codec, index));
        if (status == 0) {
            // A bootstrap image must not count as continuous video. Only report
            // milestones, never buffer contents, timestamps or application data.
            d->countOutput();
            switch (++d->submittedFrames) {
                case 1: std::puts("CLOUD: SDK_DECODER_FIRST_RENDER_SUBMITTED"); break;
                case 2: std::puts("CLOUD: SDK_DECODER_RENDER_SECOND"); break;
                case 10: std::puts("CLOUD: SDK_DECODER_RENDER_TEN"); break;
                case 60: std::puts("CLOUD: SDK_DECODER_RENDER_SIXTY"); break;
                case 300: std::puts("CLOUD: SDK_DECODER_RENDER_THREE_HUNDRED"); break;
                default: break;
            }
        } else {
            std::puts("CLOUD: SDK_DECODER_RENDER_FAILED");
        }
        return status;
    }
    return Status(OH_VideoDecoder_FreeOutputBuffer(d->codec, index));
}

// Local framework regression only. One 1280x720 gray IDR, no audio, I/O or session.
// ffmpeg -f lavfi -i color=c=gray:s=1280x720:r=30 -frames:v 1 -pix_fmt yuv420p
//   -c:v libx264 -profile:v high -tune zerolatency -x264-params threads=1:keyint=1:repeat-headers=1
//   -bsf:v filter_units=remove_types=6 -f h264 -
bool AuditGuestSurfaceDecoder(OHNativeWindow* window, bool (*consume)(void*), void* context)
{
    static constexpr uint8_t frame[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x10, 0x1f, 0xac, 0xb8, 0x0a, 0x00, 0xb7, 0x60, 0x22, 0x00,
        0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x79, 0x08, 0x00, 0x00, 0x00, 0x01, 0x68, 0xee,
        0x0f, 0x2c, 0x8b, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x04, 0xbf, 0xfe, 0xf7, 0xad, 0xdf, 0x81,
        0x36, 0x81, 0x5a, 0xee, 0x95, 0xce, 0x2d, 0x32, 0xea, 0xe5, 0x0d, 0x0f, 0x54, 0x7d, 0xa5, 0x29,
        0x9e, 0x2d, 0x92, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
        0x31, 0x89, 0xad, 0x0e, 0x6d, 0x44, 0x70, 0xe1, 0xfe, 0x83, 0xc0, 0x00, 0x00, 0x03, 0x00, 0x00,
        0x7c, 0x80, 0x00, 0x63, 0x00, 0x00, 0x8a, 0x80, 0x01, 0x0b, 0x00, 0x03, 0x50, 0x00, 0x0c, 0x90,
        0x00, 0x38, 0x80, 0x00, 0xfe, 0x00, 0x04, 0xc8, 0x00, 0x21, 0xa0, 0x00, 0xfb, 0x00, 0x06, 0x28,
        0x00, 0x3a, 0xc0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
        0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
        0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0xd9, 0x81,
    };
    if (!window || !consume) return false;
    auto* decoder = AMediaCodec_createCodecByName("c2.guest.avc.decoder");
    if (!decoder) return false;
    struct Cleanup {
        Decoder* d;
        bool running = false;
        ~Cleanup() {
            if (running) AMediaCodec_stop(d);
            AMediaCodec_delete(d);
        }
    } cleanup{decoder};
    OH_AVFormat* format = OH_AVFormat_CreateVideoFormat("video/avc", 1280, 720);
    if (!format) return false;
    const int status = AMediaCodec_configure(decoder, format, window, nullptr, 0);
    OH_AVFormat_Destroy(format);
    if (status || AMediaCodec_start(decoder)) return false;
    cleanup.running = true;
    // End-of-stream flushes delayed output even when the codec reorders frames.
    for (int packet = 0; packet < 2; ++packet) {
        const ssize_t slot = AMediaCodec_dequeueInputBuffer(decoder, 500000);
        if (slot < 0) { std::puts("FRAMEWORK: VIDEO_FIXTURE_INPUT_FAILED"); return false; }
        if (packet == 0) {
            size_t space = 0;
            auto* data = AMediaCodec_getInputBuffer(decoder, slot, &space);
            if (!data || space < sizeof(frame)) return false;
            std::memcpy(data, frame, sizeof(frame));
        }
        if (AMediaCodec_queueInputBuffer(decoder, slot, 0, packet ? 0 : sizeof(frame), packet ? 33333 : 0,
                                        packet ? 4 : 1)) return false;
    }
    for (int attempts = 0; attempts < 8; ++attempts) {
        BufferInfo info{};
        const ssize_t slot = AMediaCodec_dequeueOutputBuffer(decoder, &info, 100000);
        if (slot == TryAgain || slot == FormatChanged) continue;
        if (slot < 0 || AMediaCodec_releaseOutputBuffer(decoder, slot, true)) break;
        return consume(context);
    }
    std::puts("FRAMEWORK: VIDEO_FIXTURE_OUTPUT_FAILED");
    return false;
}

void glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image)
{
    // The Harmony GLESv3 import archive exposes this extension through EGL.
    static auto bind = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (bind) bind(target, image);
    else std::puts("CLOUD: SDK_EGL_IMAGE_EXTENSION_UNAVAILABLE");
}
}
