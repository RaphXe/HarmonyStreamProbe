#include "framework_bitmap.h"

#include <multimedia/image_framework/image/image_source_native.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <native_color_space_manager/native_color_space_manager.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace {

template<typename T>
T* Pointer(jlong handle)
{
    return reinterpret_cast<T*>(static_cast<uintptr_t>(handle));
}

template<typename T>
jlong Address(T* value)
{
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(value));
}

void Throw(JNIEnv* env, const char* name, const char* message)
{
    if (jclass exception = env->FindClass(name)) {
        env->ThrowNew(exception, message);
        env->DeleteLocalRef(exception);
    }
}

void DecodeError(JNIEnv* env, const char* message)
{
    Throw(env, "java/io/IOException", message);
}

using ImageSource = std::unique_ptr<OH_ImageSourceNative, decltype(&OH_ImageSourceNative_Release)>;
using SourceInfo = std::unique_ptr<OH_ImageSource_Info, decltype(&OH_ImageSourceInfo_Release)>;
using Options = std::unique_ptr<OH_DecodingOptions, decltype(&OH_DecodingOptions_Release)>;
using Pixelmap = std::unique_ptr<OH_PixelmapNative, decltype(&OH_PixelmapNative_Release)>;
using PixelInfo = std::unique_ptr<OH_Pixelmap_ImageInfo, decltype(&OH_PixelmapImageInfo_Release)>;
using DrawingBitmap = std::unique_ptr<OH_Drawing_Bitmap, decltype(&OH_Drawing_BitmapDestroy)>;

struct Decoder {
    // Keep the stream buffer valid for the lifetime of the native image source.
    std::vector<uint8_t> bytes;
    ImageSource source{nullptr, OH_ImageSourceNative_Release};
    std::vector<uint8_t> patch;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t decodedWidth = 0;
    uint32_t decodedHeight = 0;
};

struct Bitmap {
    // Destroy the borrowed view before its backing allocation.
    DrawingBitmap storage{nullptr, OH_Drawing_BitmapDestroy};
    uint32_t capacity = 0;
    DrawingBitmap pixels{nullptr, OH_Drawing_BitmapDestroy};
    uint32_t stride = 0;
    bool immutable = true;
    bool hasAlpha = true;
    bool mipmap = false;
};

struct PixelLock {
    explicit PixelLock(OH_PixelmapNative* map) : pixelmap(map) {}
    ~PixelLock()
    {
        if (address) OH_PixelmapNative_UnaccessPixels(pixelmap);
    }
    bool Lock()
    {
        const auto status = OH_PixelmapNative_AccessPixels(pixelmap, &address);
        if (status == IMAGE_SUCCESS && address) return true;
        std::printf("CLOUD: PNG_PIXELMAP_ACCESS_FAILED status=%d\n", status);
        return false;
    }

    OH_PixelmapNative* pixelmap;
    void* address = nullptr;
};

constexpr uint64_t maxPixels = 32ull * 1024 * 1024;
constexpr size_t maxEncoded = 64u * 1024 * 1024;
constexpr uint8_t pngMagic[] = {137, 80, 78, 71, 13, 10, 26, 10};
jmethodID decoderConstructor;
jmethodID bitmapConstructor;
uint32_t BigEndian32(const uint8_t* bytes)
{
    return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) | bytes[3];
}

bool AllowedSize(uint32_t w, uint32_t h)
{
    return w && h && w <= 32766 && h <= 32766 && uint64_t(w) * h <= maxPixels;
}

void WriteNative32(uint8_t* position, uint32_t value) {
    std::memcpy(position, &value, sizeof(value));
}
uint32_t Native32(const uint8_t* position) {
    uint32_t value;
    std::memcpy(&value, position, sizeof(value));
    return value;
}

bool ReadPngMetadata(Decoder& decoder)
{
    const auto& data = decoder.bytes;
    if (data.size() < 33 || std::memcmp(data.data(), pngMagic, sizeof(pngMagic)) != 0) return false;
    decoder.width = BigEndian32(data.data() + 16);
    decoder.height = BigEndian32(data.data() + 20);
    if (!AllowedSize(decoder.width, decoder.height)) return false;
    for (size_t offset = sizeof(pngMagic); offset + 12 <= data.size();) {
        const uint32_t length = BigEndian32(data.data() + offset);
        if (length > data.size() - offset - 12) return false;
        const uint8_t* type = data.data() + offset + 4;
        if (std::memcmp(type, "acTL", 4) == 0) return false;
        if (std::memcmp(type, "npTc", 4) == 0) {
            const uint8_t* chunk = type + 4;
            if (length < 32 || !decoder.patch.empty()) return false;
            const unsigned nx = chunk[1], ny = chunk[2], nc = chunk[3];
            if (!nx || !ny || nx % 2 || ny % 2 || length != 32 + 4 * (nx + ny + nc)) return false;
            decoder.patch.assign(chunk, chunk + length);
            auto* patch = decoder.patch.data();
            patch[0] = 1;
            WriteNative32(patch + 4, 32);
            WriteNative32(patch + 8, 32 + 4 * nx);
            WriteNative32(patch + 28, 32 + 4 * (nx + ny));
            for (unsigned i = 0; i < 4; ++i) {
                const uint32_t padding = BigEndian32(chunk + 12 + 4 * i);
                if (padding > (i < 2 ? decoder.width : decoder.height)) return false;
                WriteNative32(patch + 12 + 4 * i, padding);
            }
            for (unsigned i = 0; i < nx + ny + nc; ++i) {
                const uint32_t value = BigEndian32(chunk + 32 + 4 * i);
                if (i < nx + ny) {
                    const uint32_t limit = i < nx ? decoder.width : decoder.height;
                    if (value > limit || (i != 0 && i != nx && value < Native32(patch + 28 + 4 * i)))
                        return false;
                }
                WriteNative32(patch + 32 + 4 * i, value);
            }
        }
        if (std::memcmp(type, "IEND", 4) == 0) return length == 0;
        offset += size_t(length) + 12;
    }
    return false;
}

std::vector<uint8_t> ScaledPatch(const Decoder& decoder, uint32_t width, uint32_t height) {
    auto patch = decoder.patch;
    if (patch.empty()) return patch;
    const double sx = double(width) / decoder.width, sy = double(height) / decoder.height;
    for (unsigned i = 0; i < 4; ++i) {
        auto* value = patch.data() + 12 + 4 * i;
        WriteNative32(value, std::lround(Native32(value) * (i < 2 ? sx : sy)));
    }
    for (unsigned i = 0; i < unsigned(patch[1]) + patch[2]; ++i) {
        auto* value = patch.data() + 32 + 4 * i;
        WriteNative32(value, std::lround(Native32(value) * (i < patch[1] ? sx : sy)));
    }
    return patch;
}

void SetPadding(JNIEnv* env, jobject rect, const std::vector<uint8_t>& patch) {
    if (!rect) return;
    jclass type = env->GetObjectClass(rect);
    jmethodID set = env->GetMethodID(type, "set", "(IIII)V");
    if (patch.empty()) {
        env->CallVoidMethod(rect, set, -1, -1, -1, -1);
    } else {
        env->CallVoidMethod(rect, set, jint(Native32(patch.data() + 12)), jint(Native32(patch.data() + 20)),
                           jint(Native32(patch.data() + 16)), jint(Native32(patch.data() + 24)));
    }
    env->DeleteLocalRef(type);
}

jbyteArray PatchBytes(JNIEnv* env, const std::vector<uint8_t>& patch) {
    if (patch.empty()) return nullptr;
    jbyteArray bytes = env->NewByteArray(patch.size());
    if (bytes) env->SetByteArrayRegion(bytes, 0, patch.size(), reinterpret_cast<const jbyte*>(patch.data()));
    return bytes;
}

bool ReadStream(JNIEnv* env, jobject stream, jbyteArray scratch, std::vector<uint8_t>& output)
{
    if (!stream || !scratch) {
        Throw(env, "java/lang/NullPointerException", "PNG input stream and scratch buffer");
        return false;
    }
    jclass type = env->GetObjectClass(stream);
    const jmethodID read = env->GetMethodID(type, "read", "([BII)I");
    const jmethodID readOne = env->GetMethodID(type, "read", "()I");
    env->DeleteLocalRef(type);
    if (!read || !readOne) return false;
    const jint capacity = env->GetArrayLength(scratch);
    if (capacity <= 0) {
        DecodeError(env, "Empty PNG stream buffer");
        return false;
    }
    for (;;) {
        const jint count = env->CallIntMethod(stream, read, scratch, 0, capacity);
        if (env->ExceptionCheck()) return false;
        if (count == -1) return true;
        if (count < -1 || count > capacity || output.size() + size_t(count) > maxEncoded) break;
        if (count == 0) {
            // Avoid a stalled decoder for streams that occasionally return an empty bulk read.
            const jint byte = env->CallIntMethod(stream, readOne);
            if (env->ExceptionCheck()) return false;
            if (byte == -1) return true;
            if (byte < 0 || byte > 255 || output.size() == maxEncoded) break;
            output.push_back(static_cast<uint8_t>(byte));
        } else {
            const size_t start = output.size();
            output.resize(start + count);
            env->GetByteArrayRegion(scratch, 0, count, reinterpret_cast<jbyte*>(output.data() + start));
            if (env->ExceptionCheck()) return false;
        }
    }
    DecodeError(env, "Invalid or oversized PNG input stream");
    return false;
}

jobject CreateDecoderFromBytes(JNIEnv* env, jclass type, std::unique_ptr<Decoder> decoder)
{
    if (!ReadPngMetadata(*decoder)) {
        DecodeError(env, "Guest software decoder requires valid static PNG data");
        return nullptr;
    }
    OH_ImageSourceNative* rawSource = nullptr;
    const auto sourceStatus = OH_ImageSourceNative_CreateFromData(
        decoder->bytes.data(), decoder->bytes.size(), &rawSource);
    decoder->source.reset(rawSource);
    OH_ImageSource_Info* rawInfo = nullptr;
    if (sourceStatus != IMAGE_SUCCESS || !decoder->source
            || OH_ImageSourceInfo_Create(&rawInfo) != IMAGE_SUCCESS) {
        DecodeError(env, "HarmonyOS could not open PNG data");
        return nullptr;
    }
    SourceInfo info(rawInfo, OH_ImageSourceInfo_Release);
    uint32_t width = 0, height = 0;
    if (OH_ImageSourceNative_GetImageInfo(decoder->source.get(), 0, info.get()) != IMAGE_SUCCESS
            || OH_ImageSourceInfo_GetWidth(info.get(), &width) != IMAGE_SUCCESS
            || OH_ImageSourceInfo_GetHeight(info.get(), &height) != IMAGE_SUCCESS
            || width != decoder->width || height != decoder->height) {
        DecodeError(env, "Invalid or oversized PNG dimensions");
        return nullptr;
    }
    jobject result = env->NewObject(type, decoderConstructor, Address(decoder.get()),
                                   jint(width), jint(height), JNI_FALSE, jboolean(!decoder->patch.empty()));
    if (result && !env->ExceptionCheck()) decoder.release();
    return result;
}

jobject CreateDecoder(JNIEnv* env, jclass type, jobject stream, jbyteArray scratch,
                      jboolean, jobject)
{
    auto decoder = std::make_unique<Decoder>();
    if (!ReadStream(env, stream, scratch, decoder->bytes)) return nullptr;
    return CreateDecoderFromBytes(env, type, std::move(decoder));
}

bool ReadAssetBytes(JNIEnv* env, jlong asset, std::vector<uint8_t>& output)
{
    if (!asset) { DecodeError(env, "ImageDecoder asset is closed"); return false; }
    // Use the existing AssetManager JNI to read the androidfw-owned asset, avoiding any cross-library C++ ABI.
    jclass manager = env->FindClass("android/content/res/AssetManager");
    if (!manager) return false;
    jmethodID remaining = env->GetStaticMethodID(manager, "nativeAssetGetRemainingLength", "(J)J");
    jmethodID read = env->GetStaticMethodID(manager, "nativeAssetRead", "(J[BII)I");
    if (!remaining || !read) { env->DeleteLocalRef(manager); return false; }
    jlong bytes = env->CallStaticLongMethod(manager, remaining, asset);
    if (env->ExceptionCheck()) { env->DeleteLocalRef(manager); return false; }
    if (bytes <= 0 || uint64_t(bytes) > maxEncoded) {
        env->DeleteLocalRef(manager); DecodeError(env, "Invalid PNG asset length"); return false;
    }
    output.resize(size_t(bytes));
    constexpr int chunkSize = 16 * 1024;
    jbyteArray scratch = env->NewByteArray(chunkSize);
    if (!scratch) { env->DeleteLocalRef(manager); return false; }
    size_t offset = 0;
    while (offset < output.size()) {
        jint want = std::min(size_t(chunkSize), output.size() - offset);
        jint count = env->CallStaticIntMethod(manager, read, asset, scratch, 0, want);
        if (env->ExceptionCheck()) break;
        if (count <= 0 || count > want) { DecodeError(env, "Incomplete PNG asset"); break; }
        env->GetByteArrayRegion(scratch, 0, count, reinterpret_cast<jbyte*>(output.data() + offset));
        if (env->ExceptionCheck()) break;
        offset += count;
    }
    env->DeleteLocalRef(scratch);
    env->DeleteLocalRef(manager);
    if (env->ExceptionCheck() || offset != output.size()) return false;
    return true;
}

jobject CreateAssetDecoder(JNIEnv* env, jclass type, jlong asset, jboolean, jobject) {
    auto decoder = std::make_unique<Decoder>();
    if (!ReadAssetBytes(env, asset, decoder->bytes)) return nullptr;
    std::printf("CLOUD: IMAGE_DECODER_ASSET_READ bytes=%zu\n", decoder->bytes.size());
    return CreateDecoderFromBytes(env, type, std::move(decoder));
}

void CloseDecoder(JNIEnv*, jclass, jlong handle)
{
    delete Pointer<Decoder>(handle);
}

void GetDecoderPadding(JNIEnv* env, jclass, jlong handle, jobject padding) {
    const auto& decoder = *Pointer<Decoder>(handle);
    SetPadding(env, padding, ScaledPatch(decoder, decoder.decodedWidth ? decoder.decodedWidth : decoder.width,
                                         decoder.decodedHeight ? decoder.decodedHeight : decoder.height));
}

jstring GetMimeType(JNIEnv* env, jclass, jlong)
{
    return env->NewStringUTF("image/png");
}

jobject GetSrgb(JNIEnv* env, jclass, jlong)
{
    jclass type = env->FindClass("android/graphics/ColorSpace");
    if (!type) return nullptr;
    jmethodID get = env->GetStaticMethodID(type, "get", "(I)Landroid/graphics/ColorSpace;");
    jobject result = get ? env->CallStaticObjectMethod(type, get, 0) : nullptr;
    env->DeleteLocalRef(type);
    return result;
}

Pixelmap DecodeRgba(Decoder& decoder, uint32_t width, uint32_t height)
{
    OH_DecodingOptions* raw = nullptr;
    if (OH_DecodingOptions_Create(&raw) != IMAGE_SUCCESS) return {nullptr, OH_PixelmapNative_Release};
    Options options(raw, OH_DecodingOptions_Release);
    Image_Size desired{width, height};
    if (OH_DecodingOptions_SetPixelFormat(raw, PIXEL_FORMAT_RGBA_8888) != IMAGE_SUCCESS
            || OH_DecodingOptions_SetDesiredDynamicRange(raw, IMAGE_DYNAMIC_RANGE_SDR) != IMAGE_SUCCESS
            || OH_DecodingOptions_SetDesiredSize(raw, &desired) != IMAGE_SUCCESS
            || OH_DecodingOptions_SetDesiredColorSpace(raw, SRGB) != IMAGE_SUCCESS) {
        return {nullptr, OH_PixelmapNative_Release};
    }
    OH_PixelmapNative* map = nullptr;
    const auto status = OH_ImageSourceNative_CreatePixelmapUsingAllocator(
        decoder.source.get(), options.get(), IMAGE_ALLOCATOR_TYPE_SHARE_MEMORY, &map);
    if (status != IMAGE_SUCCESS) std::printf("CLOUD: PNG_PIXELMAP_DECODE_FAILED status=%d\n", status);
    Pixelmap result(map, OH_PixelmapNative_Release);
    return status == IMAGE_SUCCESS ? std::move(result) : Pixelmap(nullptr, OH_PixelmapNative_Release);
}

bool CopyRgba(Bitmap& bitmap, OH_PixelmapNative* map, uint32_t width, uint32_t height)
{
    OH_Pixelmap_ImageInfo* rawInfo = nullptr;
    if (OH_PixelmapImageInfo_Create(&rawInfo) != IMAGE_SUCCESS) return false;
    PixelInfo info(rawInfo, OH_PixelmapImageInfo_Release);
    uint32_t sourceWidth = 0, sourceHeight = 0, sourceStride = 0;
    int32_t format = 0, alpha = PIXELMAP_ALPHA_TYPE_UNKNOWN;
    const auto infoStatus = OH_PixelmapNative_GetImageInfo(map, rawInfo);
    const auto widthStatus = OH_PixelmapImageInfo_GetWidth(rawInfo, &sourceWidth);
    const auto heightStatus = OH_PixelmapImageInfo_GetHeight(rawInfo, &sourceHeight);
    const auto strideStatus = OH_PixelmapImageInfo_GetRowStride(rawInfo, &sourceStride);
    const auto formatStatus = OH_PixelmapImageInfo_GetPixelFormat(rawInfo, &format);
    const auto alphaStatus = OH_PixelmapImageInfo_GetAlphaMode(rawInfo, &alpha);
    if (infoStatus || widthStatus || heightStatus || strideStatus || formatStatus || alphaStatus
            || sourceWidth != width || sourceHeight != height
            || (format != PIXEL_FORMAT_RGBA_8888 && format != PIXEL_FORMAT_BGRA_8888)
            || alpha < PIXELMAP_ALPHA_TYPE_OPAQUE || alpha > PIXELMAP_ALPHA_TYPE_UNPREMULTIPLIED
            || sourceStride < width * 4) {
        std::printf("CLOUD: PNG_PIXELMAP_METADATA_FAILED result=%d,%d,%d,%d,%d,%d"
                    " expected=%ux%u actual=%ux%u stride=%u format=%d alpha=%d\n",
                    infoStatus, widthStatus, heightStatus, strideStatus, formatStatus, alphaStatus,
                    width, height, sourceWidth, sourceHeight, sourceStride, format, alpha);
        return false;
    }

    bitmap.hasAlpha = alpha != PIXELMAP_ALPHA_TYPE_OPAQUE;
    const OH_Drawing_BitmapFormat surfaceFormat{COLOR_FORMAT_RGBA_8888,
                                               bitmap.hasAlpha ? ALPHA_FORMAT_PREMUL : ALPHA_FORMAT_OPAQUE};
    bitmap.pixels.reset(OH_Drawing_BitmapCreate());
    if (!bitmap.pixels) return false;
    OH_Drawing_BitmapBuild(bitmap.pixels.get(), width, height, &surfaceFormat);
    auto* out = static_cast<uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap.pixels.get()));
    if (!out || OH_Drawing_BitmapGetRowBytes(bitmap.pixels.get(), &bitmap.stride) != 0
            || bitmap.stride < width * 4) return false;
    PixelLock access(map);
    if (!access.Lock()) return false;
    const auto* input = static_cast<const uint8_t*>(access.address);
    for (uint32_t y = 0; y < height; ++y) {
        const auto* src = input + size_t(y) * sourceStride;
        auto* dst = out + size_t(y) * bitmap.stride;
        std::memcpy(dst, src, width * 4);
        if (format == PIXEL_FORMAT_RGBA_8888 && alpha == PIXELMAP_ALPHA_TYPE_PREMULTIPLIED) continue;
        for (uint32_t x = 0; x < width; ++x) {
            auto* rgba = dst + x * 4;
            if (format == PIXEL_FORMAT_BGRA_8888) std::swap(rgba[0], rgba[2]);
            if (!bitmap.hasAlpha) {
                rgba[3] = 255;
                continue;
            }
            if (alpha == PIXELMAP_ALPHA_TYPE_UNPREMULTIPLIED) {
                for (unsigned c = 0; c < 3; ++c) rgba[c] = (uint32_t(rgba[c]) * rgba[3] + 127) / 255;
            }
        }
    }
    return true;
}

jobject DecodeBitmap(JNIEnv* env, jclass, jlong handle, jobject, jboolean postProcess,
                     jint width, jint height, jobject crop, jboolean mutablePixels, jint allocator,
                     jboolean unpremultiplied, jboolean, jboolean alphaMask, jlong colorSpace,
                     jboolean extended)
{
    if (!handle || width <= 0 || height <= 0 || !AllowedSize(width, height)) {
        DecodeError(env, "Invalid software Bitmap dimensions");
        return nullptr;
    }
    if (allocator > 1 || crop || postProcess || unpremultiplied || alphaMask || colorSpace || extended) {
        Throw(env, "java/lang/UnsupportedOperationException",
              "Guest PNG decoder requires a premultiplied sRGB software Bitmap without crop or post-processing");
        return nullptr;
    }
    auto& decoder = *Pointer<Decoder>(handle);
    auto map = DecodeRgba(decoder, width, height);
    auto bitmap = std::make_unique<Bitmap>();
    bitmap->immutable = !mutablePixels;
    if (!map || !CopyRgba(*bitmap, map.get(), width, height)) {
        DecodeError(env, "HarmonyOS could not decode PNG pixels into a software Bitmap");
        return nullptr;
    }
    jclass type = env->FindClass("android/graphics/Bitmap");
    if (!type) return nullptr;
    jbyteArray chunk = PatchBytes(env, ScaledPatch(decoder, width, height));
    if (env->ExceptionCheck()) { env->DeleteLocalRef(type); return nullptr; }
    jobject result = env->NewObject(type, bitmapConstructor, Address(bitmap.get()), width, height, -1,
                                   JNI_TRUE, chunk, nullptr, JNI_TRUE);
    if (chunk) env->DeleteLocalRef(chunk);
    env->DeleteLocalRef(type);
    if (result && !env->ExceptionCheck()) {
        bitmap.release();
        decoder.decodedWidth = width;
        decoder.decodedHeight = height;
    }
    return result;
}

jobject NewSoftwareBitmap(JNIEnv* env, std::unique_ptr<Bitmap> bitmap, jint width, jint height,
                          jbyteArray chunk = nullptr) {
    jclass type = env->FindClass("android/graphics/Bitmap");
    if (!type) return nullptr;
    jobject result = env->NewObject(type, bitmapConstructor, Address(bitmap.get()), width, height, -1,
                                   JNI_TRUE, chunk, nullptr, JNI_TRUE);
    env->DeleteLocalRef(type);
    if (result && !env->ExceptionCheck()) bitmap.release();
    return result;
}

jobject FactoryDecode(JNIEnv* env, std::unique_ptr<Decoder> decoder, jobject padding, jobject options) {
    if (!ReadPngMetadata(*decoder)) return nullptr;
    OH_ImageSourceNative* raw = nullptr;
    if (OH_ImageSourceNative_CreateFromData(decoder->bytes.data(), decoder->bytes.size(), &raw) != IMAGE_SUCCESS) return nullptr;
    decoder->source.reset(raw);
    OH_ImageSource_Info* rawInfo = nullptr;
    if (OH_ImageSourceInfo_Create(&rawInfo) != IMAGE_SUCCESS) return nullptr;
    SourceInfo info(rawInfo, OH_ImageSourceInfo_Release);
    uint32_t width=0,height=0;
    if (OH_ImageSourceNative_GetImageInfo(raw,0,rawInfo) || OH_ImageSourceInfo_GetWidth(rawInfo,&width) ||
        OH_ImageSourceInfo_GetHeight(rawInfo,&height) || width != decoder->width || height != decoder->height) return nullptr;
    bool mutablePixels = false;
    if (options) {
        jclass type = env->GetObjectClass(options);
        auto field = [&](const char* name, const char* sig) { return env->GetFieldID(type,name,sig); };
        auto getInt = [&](const char* name) { return env->GetIntField(options,field(name,"I")); };
        auto getBool = [&](const char* name) { return env->GetBooleanField(options,field(name,"Z")); };
        const jint sample = std::max(1,getInt("inSampleSize"));
        width=std::max(1u,width/sample);height=std::max(1u,height/sample);
        mutablePixels=getBool("inMutable");
        if (env->GetObjectField(options,field("inBitmap","Landroid/graphics/Bitmap;"))) {
            Throw(env,"java/lang/IllegalArgumentException","Guest BitmapFactory cannot reuse inBitmap");return nullptr;
        }
        env->SetIntField(options,field("outWidth","I"),width);
        env->SetIntField(options,field("outHeight","I"),height);
        env->SetObjectField(options,field("outMimeType","Ljava/lang/String;"),env->NewStringUTF("image/png"));
        if (getBool("inJustDecodeBounds")) return nullptr;
        const int density=getInt("inDensity"), target=getInt("inTargetDensity"), screen=getInt("inScreenDensity");
        if (getBool("inScaled") && density>0 && target>0 && density!=screen && density!=target) {
            width=std::max(1l,std::lround(double(width)*target/density));
            height=std::max(1l,std::lround(double(height)*target/density));
        }
        if (env->ExceptionCheck() || !AllowedSize(width,height)) return nullptr;
    }
    const auto patch = ScaledPatch(*decoder, width, height);
    SetPadding(env, padding, patch);
    auto map=DecodeRgba(*decoder,width,height);
    auto bitmap=std::make_unique<Bitmap>(); bitmap->immutable=!mutablePixels;
    if (!map || !CopyRgba(*bitmap,map.get(),width,height)) return nullptr;
    std::printf("CLOUD: BITMAP_FACTORY_PNG size=%ux%u\n",width,height);
    jbyteArray chunk = PatchBytes(env, patch);
    if (env->ExceptionCheck()) return nullptr;
    jobject result = NewSoftwareBitmap(env,std::move(bitmap),width,height,chunk);
    if (chunk) env->DeleteLocalRef(chunk);
    return result;
}

jobject FactoryAsset(JNIEnv* env,jclass,jlong asset,jobject padding,jobject options,jlong,jlong) {
    auto decoder=std::make_unique<Decoder>();
    if (!ReadAssetBytes(env,asset,decoder->bytes)) return nullptr;
    return FactoryDecode(env,std::move(decoder),padding,options);
}
jobject FactoryStream(JNIEnv* env,jclass,jobject stream,jbyteArray scratch,jobject padding,jobject options,jlong,jlong) {
    auto decoder=std::make_unique<Decoder>();
    if (!ReadStream(env,stream,scratch,decoder->bytes)) return nullptr;
    return FactoryDecode(env,std::move(decoder),padding,options);
}
jobject FactoryBytes(JNIEnv* env,jclass,jbyteArray bytes,jint offset,jint length,jobject options,jlong,jlong) {
    if (!bytes || offset<0 || length<0 || offset>env->GetArrayLength(bytes)-length || size_t(length)>maxEncoded) return nullptr;
    auto decoder=std::make_unique<Decoder>();decoder->bytes.resize(length);
    env->GetByteArrayRegion(bytes,offset,length,reinterpret_cast<jbyte*>(decoder->bytes.data()));
    if (env->ExceptionCheck()) return nullptr;
    return FactoryDecode(env,std::move(decoder),nullptr,options);
}

std::unique_ptr<Bitmap> AllocateBitmap(jint width,jint height,bool mutablePixels) {
    if (width<=0 || height<=0 || !AllowedSize(width,height)) return nullptr;
    auto bitmap=std::make_unique<Bitmap>();bitmap->immutable=!mutablePixels;
    bitmap->pixels.reset(OH_Drawing_BitmapCreate());
    const OH_Drawing_BitmapFormat format{COLOR_FORMAT_RGBA_8888,ALPHA_FORMAT_PREMUL};
    OH_Drawing_BitmapBuild(bitmap->pixels.get(),width,height,&format);
    if (!OH_Drawing_BitmapGetPixels(bitmap->pixels.get()) || OH_Drawing_BitmapGetRowBytes(bitmap->pixels.get(),&bitmap->stride)) return nullptr;
    return bitmap;
}
void PutArgb(uint8_t* dst,uint32_t argb) {
    const uint32_t a=argb>>24;dst[0]=((argb>>16&255)*a+127)/255;dst[1]=((argb>>8&255)*a+127)/255;
    dst[2]=((argb&255)*a+127)/255;dst[3]=a;
}
jobject MakeBitmap(JNIEnv* env,jclass,jintArray colors,jint offset,jint stride,jint width,jint height,jint config,jboolean mutablePixels,jlong) {
    if (config!=5) { Throw(env,"java/lang/UnsupportedOperationException","Guest Bitmap creation requires ARGB_8888");return nullptr; }
    auto bitmap=AllocateBitmap(width,height,mutablePixels);
    if (!bitmap) { Throw(env,"java/lang/OutOfMemoryError","Cannot allocate guest Bitmap");return nullptr; }
    auto* pixels=static_cast<uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap->pixels.get()));
    if (colors) {
        std::vector<jint> row(width);
        for (int y=0;y<height;y++) {
            env->GetIntArrayRegion(colors,offset+y*stride,width,row.data());if(env->ExceptionCheck())return nullptr;
            for (int x=0;x<width;x++)PutArgb(pixels+size_t(y)*bitmap->stride+4*x,row[x]);
        }
    } else std::memset(pixels,0,size_t(height)*bitmap->stride);
    return NewSoftwareBitmap(env,std::move(bitmap),width,height);
}
void SetBitmapAlpha(JNIEnv*,jclass,jlong handle,jboolean alpha,jboolean) { Pointer<Bitmap>(handle)->hasAlpha=alpha; }
void SetPremultiplied(JNIEnv*,jclass,jlong,jboolean) { /* All software pixels remain premultiplied. */ }
void EraseBitmap(JNIEnv*,jclass,jlong handle,jint color) {
    auto& bitmap=*Pointer<Bitmap>(handle); if(!bitmap.pixels)return;
    auto* pixels=static_cast<uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap.pixels.get()));
    for(uint32_t y=0;y<OH_Drawing_BitmapGetHeight(bitmap.pixels.get());y++)
        for(uint32_t x=0;x<OH_Drawing_BitmapGetWidth(bitmap.pixels.get());x++)PutArgb(pixels+size_t(y)*bitmap.stride+x*4,color);
}

// Bitmap.java advances the cursor after the native copy. Positions and offsets
// use the buffer's element size, while the bitmap count includes row padding.
template<bool fromBuffer>
void CopyBitmapBuffer(JNIEnv* env, jclass, jlong handle, jobject buffer)
{
    auto* bitmap = Pointer<Bitmap>(handle);
    if (!bitmap || !bitmap->pixels || !buffer) {
        Throw(env, "java/lang/IllegalStateException", "Missing bitmap or pixel buffer");
        return;
    }
    auto* pixels = OH_Drawing_BitmapGetPixels(bitmap->pixels.get());
    const size_t count = size_t(bitmap->stride) * OH_Drawing_BitmapGetHeight(bitmap->pixels.get());
    if (!pixels || count == 0) return;

    auto type = env->GetObjectClass(buffer);
    auto integer = [&](const char* name) {
        return env->CallIntMethod(buffer, env->GetMethodID(type, name, "()I"));
    };
    const size_t unit = env->IsInstanceOf(buffer, env->FindClass("java/nio/ByteBuffer")) ? 1 :
                        env->IsInstanceOf(buffer, env->FindClass("java/nio/ShortBuffer")) ? 2 : 4;
    const jint position = integer("position");
    const jint remaining = integer("remaining");
    if (env->ExceptionCheck()) return;
    if (position < 0 || remaining < 0 || size_t(remaining) * unit < count) {
        Throw(env, "java/lang/IllegalArgumentException", "Insufficient pixel buffer");
        return;
    }
    auto copy = [&](void* base, size_t offset) {
        auto* data = static_cast<uint8_t*>(base) + offset * unit;
        if (fromBuffer) std::memcpy(pixels, data, count);
        else std::memcpy(data, pixels, count);
    };
    if (!fromBuffer && env->CallBooleanMethod(buffer, env->GetMethodID(type, "isReadOnly", "()Z"))) {
        jclass error = env->FindClass("java/nio/ReadOnlyBufferException");
        jmethodID init = env->GetMethodID(error, "<init>", "()V");
        auto exception = static_cast<jthrowable>(env->NewObject(error, init));
        if (exception) env->Throw(exception);
        return;
    }
    if (env->CallBooleanMethod(buffer, env->GetMethodID(type, "isDirect", "()Z"))) {
        void* base = env->GetDirectBufferAddress(buffer);
        if (!base || env->GetDirectBufferCapacity(buffer) < jlong(position) + remaining) {
            Throw(env, "java/lang/IllegalArgumentException", "Invalid direct pixel buffer");
            return;
        }
        copy(base, position);
        return;
    }
    auto array = static_cast<jarray>(env->CallObjectMethod(buffer,
        env->GetMethodID(type, "array", "()Ljava/lang/Object;")));
    if (!array || env->ExceptionCheck()) return;
    const jlong offset = jlong(integer("arrayOffset")) + position;
    if (env->ExceptionCheck()) return;
    if (offset < 0 || offset + remaining > env->GetArrayLength(array)) {
        Throw(env, "java/lang/IllegalArgumentException", "Invalid pixel array offset");
        return;
    }
    void* bytes = env->GetPrimitiveArrayCritical(array, nullptr);
    if (!bytes) return;
    copy(bytes, offset);
    env->ReleasePrimitiveArrayCritical(array, bytes, fromBuffer ? JNI_ABORT : 0);
}

void FreeBitmap(void* bitmap) { delete static_cast<Bitmap*>(bitmap); }
jlong BitmapFinalizer(JNIEnv*, jclass) { return Address(&FreeBitmap); }
void RecycleBitmap(JNIEnv*, jclass, jlong handle) {
    auto* bitmap = Pointer<Bitmap>(handle);
    bitmap->pixels.reset();
    bitmap->storage.reset();
}
jint BitmapStride(JNIEnv*, jclass, jlong handle) { return Pointer<Bitmap>(handle)->stride; }
jint BitmapAllocation(JNIEnv*, jclass, jlong handle)
{
    const auto& bitmap = *Pointer<Bitmap>(handle);
    if (bitmap.storage) return bitmap.capacity;
    return bitmap.pixels ? bitmap.stride * OH_Drawing_BitmapGetHeight(bitmap.pixels.get()) : 0;
}
void ReconfigureBitmap(JNIEnv* env, jclass, jlong handle, jint width, jint height,
                       jint config, jboolean premultiplied)
{
    auto* bitmap = Pointer<Bitmap>(handle);
    if (!bitmap || !bitmap->pixels || bitmap->immutable) {
        Throw(env, "java/lang/IllegalStateException", "Expected a mutable software bitmap");
        return;
    }
    if (config != 5 || (bitmap->hasAlpha && !premultiplied)) {
        Throw(env, "java/lang/IllegalArgumentException", "Expected premultiplied ARGB_8888");
        return;
    }
    const jint capacity = BitmapAllocation(env, nullptr, handle);
    if (width <= 0 || height <= 0 || !AllowedSize(width, height) ||
            int64_t(width) * height * 4 > capacity) {
        Throw(env, "java/lang/IllegalArgumentException", "Bitmap exceeds its original allocation");
        return;
    }
    // The drawing view borrows the original pixels. Commit only after building a valid view.
    OH_Drawing_Image_Info info{width, height, COLOR_FORMAT_RGBA_8888,
                               bitmap->hasAlpha ? ALPHA_FORMAT_PREMUL : ALPHA_FORMAT_OPAQUE};
    void* data = OH_Drawing_BitmapGetPixels(bitmap->pixels.get());
    uint32_t stride = uint32_t(width) * 4;
    DrawingBitmap view(OH_Drawing_BitmapCreateFromPixels(&info, data, stride), OH_Drawing_BitmapDestroy);
    if (!view || OH_Drawing_BitmapGetPixels(view.get()) != data) {
        Throw(env, "java/lang/OutOfMemoryError", "Cannot create a bitmap view");
        return;
    }
    if (!bitmap->storage) {
        bitmap->capacity = capacity;
        bitmap->storage = std::move(bitmap->pixels);
    }
    bitmap->pixels = std::move(view);
    bitmap->stride = stride;
    bitmap->mipmap = false;
    std::puts("CLOUD: BITMAP_RECONFIGURE_RETURN");
}
jint BitmapConfig(JNIEnv*, jclass, jlong) { return 5; } // ARGB_8888 in Android 11 Bitmap.Config.
jboolean BitmapImmutable(jlong handle) { return Pointer<Bitmap>(handle)->immutable; } // @CriticalNative.
void MarkBitmapImmutable(JNIEnv*, jclass, jlong handle) { Pointer<Bitmap>(handle)->immutable = true; }
jboolean BitmapSrgb(JNIEnv*, jclass, jlong) { return JNI_TRUE; }
jboolean BitmapHasAlpha(JNIEnv*, jclass, jlong handle) { return Pointer<Bitmap>(handle)->hasAlpha; }
jboolean BitmapPremultiplied(JNIEnv*, jclass, jlong handle) { return Pointer<Bitmap>(handle)->hasAlpha; }
jboolean BitmapHasMipMap(JNIEnv*, jclass, jlong handle) { return Pointer<Bitmap>(handle)->mipmap; }
void BitmapSetMipMap(JNIEnv*, jclass, jlong handle, jboolean value) { Pointer<Bitmap>(handle)->mipmap = value; }

uint32_t Argb(const uint8_t* pixel)
{
    const uint32_t alpha = pixel[3];
    auto straight = [alpha](uint32_t premul) { return alpha ? std::min(255u, (premul * 255 + alpha / 2) / alpha) : 0; };
    return (alpha << 24) | (straight(pixel[0]) << 16) | (straight(pixel[1]) << 8) | straight(pixel[2]);
}

jint BitmapPixel(JNIEnv* env, jclass, jlong handle, jint x, jint y)
{
    const auto& bitmap = *Pointer<Bitmap>(handle);
    if (!bitmap.pixels || x < 0 || y < 0 || uint32_t(x) >= OH_Drawing_BitmapGetWidth(bitmap.pixels.get())
            || uint32_t(y) >= OH_Drawing_BitmapGetHeight(bitmap.pixels.get())) {
        Throw(env, "java/lang/IllegalArgumentException", "Pixel is outside the software Bitmap");
        return 0;
    }
    const auto* bytes = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap.pixels.get()));
    return static_cast<jint>(Argb(bytes + size_t(y) * bitmap.stride + size_t(x) * 4));
}

void BitmapPixels(JNIEnv* env, jclass, jlong handle, jintArray destination, jint offset, jint stride,
                  jint x, jint y, jint width, jint height)
{
    const auto& bitmap = *Pointer<Bitmap>(handle);
    // Bitmap.getPixels validates coordinates, offset and stride before invoking this method.
    if (!bitmap.pixels) return;
    const auto* bytes = static_cast<const uint8_t*>(OH_Drawing_BitmapGetPixels(bitmap.pixels.get()));
    std::vector<jint> row(width);
    for (jint dy = 0; dy < height; ++dy) {
        const auto* src = bytes + size_t(y + dy) * bitmap.stride + size_t(x) * 4;
        for (jint dx = 0; dx < width; ++dx) row[dx] = static_cast<jint>(Argb(src + size_t(dx) * 4));
        env->SetIntArrayRegion(destination, offset + dy * stride, width, row.data());
        if (env->ExceptionCheck()) return;
    }
}

#define METHOD(name, signature, fn) {name, signature, reinterpret_cast<void*>(fn)}
}  // namespace

OH_Drawing_Bitmap* GetGuestBitmapForDrawing(JNIEnv* env, jlong handle)
{
    const auto* bitmap = Pointer<Bitmap>(handle);
    if (bitmap && bitmap->pixels) return bitmap->pixels.get();
    Throw(env, "java/lang/IllegalStateException", "Software Bitmap was recycled");
    return nullptr;
}

bool RegisterGuestBitmapGraphics(JNIEnv* env)
{
    jclass decoder = env->FindClass("android/graphics/ImageDecoder");
    if (!decoder) return false;
    jclass bitmap = env->FindClass("android/graphics/Bitmap");
    if (!bitmap) return false;
    decoderConstructor = env->GetMethodID(decoder, "<init>", "(JIIZZ)V");
    if (!decoderConstructor) return false;
    bitmapConstructor = env->GetMethodID(bitmap, "<init>", "(JIIIZ[BLandroid/graphics/NinePatch$InsetStruct;Z)V");
    if (!bitmapConstructor) return false;
    const JNINativeMethod decoderMethods[] = {
        METHOD("nCreate", "(Ljava/io/InputStream;[BZLandroid/graphics/ImageDecoder$Source;)Landroid/graphics/ImageDecoder;", CreateDecoder),
        METHOD("nCreate", "(JZLandroid/graphics/ImageDecoder$Source;)Landroid/graphics/ImageDecoder;", CreateAssetDecoder),
        METHOD("nDecodeBitmap", "(JLandroid/graphics/ImageDecoder;ZIILandroid/graphics/Rect;ZIZZZJZ)Landroid/graphics/Bitmap;", DecodeBitmap),
        METHOD("nClose", "(J)V", CloseDecoder),
        METHOD("nGetMimeType", "(J)Ljava/lang/String;", GetMimeType),
        METHOD("nGetPadding", "(JLandroid/graphics/Rect;)V", GetDecoderPadding),
        METHOD("nGetColorSpace", "(J)Landroid/graphics/ColorSpace;", GetSrgb),
    };
    const JNINativeMethod bitmapMethods[] = {
        METHOD("nativeCreate", "([IIIIIIZJ)Landroid/graphics/Bitmap;", MakeBitmap),
        METHOD("nativeSetHasAlpha", "(JZZ)V", SetBitmapAlpha),
        METHOD("nativeSetPremultiplied", "(JZ)V", SetPremultiplied),
        METHOD("nativeErase", "(JI)V", EraseBitmap),
        METHOD("nativeGetNativeFinalizer", "()J", BitmapFinalizer),
        METHOD("nativeRecycle", "(J)V", RecycleBitmap),
        METHOD("nativeCopyPixelsFromBuffer", "(JLjava/nio/Buffer;)V", CopyBitmapBuffer<true>),
        METHOD("nativeCopyPixelsToBuffer", "(JLjava/nio/Buffer;)V", CopyBitmapBuffer<false>),
        METHOD("nativeReconfigure", "(JIIIZ)V", ReconfigureBitmap),
        METHOD("nativeRowBytes", "(J)I", BitmapStride),
        METHOD("nativeGetAllocationByteCount", "(J)I", BitmapAllocation),
        METHOD("nativeConfig", "(J)I", BitmapConfig),
        METHOD("nativeIsImmutable", "(J)Z", BitmapImmutable),
        METHOD("nativeSetImmutable", "(J)V", MarkBitmapImmutable),
        METHOD("nativeHasAlpha", "(J)Z", BitmapHasAlpha),
        METHOD("nativeIsPremultiplied", "(J)Z", BitmapPremultiplied),
        METHOD("nativeHasMipMap", "(J)Z", BitmapHasMipMap),
        METHOD("nativeSetHasMipMap", "(JZ)V", BitmapSetMipMap),
        METHOD("nativeComputeColorSpace", "(J)Landroid/graphics/ColorSpace;", GetSrgb),
        METHOD("nativeIsSRGB", "(J)Z", BitmapSrgb),
        METHOD("nativeGetPixel", "(JII)I", BitmapPixel),
        METHOD("nativeGetPixels", "(J[IIIIIII)V", BitmapPixels),
    };
    const bool success = env->RegisterNatives(decoder, decoderMethods,
                            sizeof(decoderMethods) / sizeof(decoderMethods[0])) == JNI_OK
        && env->RegisterNatives(bitmap, bitmapMethods,
                            sizeof(bitmapMethods) / sizeof(bitmapMethods[0])) == JNI_OK;
    env->DeleteLocalRef(bitmap);
    env->DeleteLocalRef(decoder);
    if (!success) return false;
    jclass factory=env->FindClass("android/graphics/BitmapFactory");
    if(!factory)return false;
    const JNINativeMethod factoryMethods[]={
        METHOD("nativeDecodeAsset","(JLandroid/graphics/Rect;Landroid/graphics/BitmapFactory$Options;JJ)Landroid/graphics/Bitmap;",FactoryAsset),
        METHOD("nativeDecodeStream","(Ljava/io/InputStream;[BLandroid/graphics/Rect;Landroid/graphics/BitmapFactory$Options;JJ)Landroid/graphics/Bitmap;",FactoryStream),
        METHOD("nativeDecodeByteArray","([BIILandroid/graphics/BitmapFactory$Options;JJ)Landroid/graphics/Bitmap;",FactoryBytes)
    };
    const bool registered=env->RegisterNatives(factory,factoryMethods,sizeof(factoryMethods)/sizeof(factoryMethods[0]))==JNI_OK;
    env->DeleteLocalRef(factory);
    return registered;
}

