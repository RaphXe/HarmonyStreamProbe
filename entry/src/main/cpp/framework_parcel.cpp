#include "framework_parcel.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace {

constexpr size_t MaxParcelSize = FrameworkParcel::MaxSize;
constexpr size_t Pad4(size_t length) { return (length + 3) & ~size_t{3}; }

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Android ARM64 Parcel is little-endian");

using ParcelBuffer = FrameworkParcel;
jfieldID parcelPointerField = nullptr;

ParcelBuffer* Buffer(jlong ptr)
{
    return reinterpret_cast<ParcelBuffer*>(static_cast<intptr_t>(ptr));
}

void Throw(JNIEnv* env, const char* type, const char* message)
{
    if (jclass error = env->FindClass(type)) {
        env->ThrowNew(error, message);
        env->DeleteLocalRef(error);
    }
}

void BadRange(JNIEnv* env)
{
    Throw(env, "java/lang/IllegalArgumentException", "Invalid Parcel byte range");
}

void NoMemory(JNIEnv* env)
{
    Throw(env, "java/lang/OutOfMemoryError", "Could not allocate Parcel data");
}

uint8_t* WriteSpace(JNIEnv* env, ParcelBuffer& parcel, size_t length)
{
    if (length > MaxParcelSize - parcel.position) {
        BadRange(env);
        return nullptr;
    }
    const size_t end = parcel.position + length;
    try {
        parcel.EnsureCapacity(end);
        if (end > parcel.bytes.size()) {
            parcel.bytes.resize(end);
        }
    } catch (const std::bad_alloc&) {
        NoMemory(env);
        return nullptr;
    }
    uint8_t* data = parcel.bytes.data() + parcel.position;
    parcel.position = end;
    return data;
}

template<typename T>
void WriteScalar(JNIEnv* env, jclass, jlong ptr, T value)
{
    if (auto* parcel = Buffer(ptr)) {
        if (auto* data = WriteSpace(env, *parcel, sizeof(T))) {
            std::memcpy(data, &value, sizeof(T));
        }
    }
}

template<typename T>
T ReadScalar(jlong ptr)
{
    T value{};
    if (auto* parcel = Buffer(ptr)) {
        if (const auto* bytes = parcel->Read(sizeof(T))) {
            std::memcpy(&value, bytes, sizeof(T));
        }
    }
    return value;
}

void WriteSequence(JNIEnv* env, ParcelBuffer& parcel, jint count, const void* value,
                   size_t length, size_t terminator)
{
    const size_t padded = Pad4(length + terminator);
    if (auto* header = WriteSpace(env, parcel, sizeof(count) + padded)) {
        std::memcpy(header, &count, sizeof(count));
        auto* payload = header + sizeof(count);
        if (length != 0) {
            std::memcpy(payload, value, length);
        }
        std::memset(payload + length, 0, padded - length);
    }
}

const uint8_t* ReadSequence(ParcelBuffer& parcel, jint& count, size_t unit, size_t terminator)
{
    const auto* header = parcel.Read(sizeof(count));
    if (!header) {
        return nullptr;
    }
    std::memcpy(&count, header, sizeof(count));
    if (count < 0) {
        return nullptr;
    }
    const size_t length = static_cast<size_t>(count) * unit;
    const auto* payload = parcel.Read(Pad4(length + terminator));
    if (!payload) {
        return nullptr;
    }
    for (size_t i = 0; i < terminator; ++i) {
        if (payload[length + i] != 0) {
            return nullptr;
        }
    }
    return payload;
}

jlong Create(JNIEnv* env, jclass)
{
    auto* parcel = new (std::nothrow) ParcelBuffer;
    if (!parcel) {
        NoMemory(env);
    }
    return static_cast<jlong>(reinterpret_cast<intptr_t>(parcel));
}

void Destroy(JNIEnv*, jclass, jlong ptr) { delete Buffer(ptr); }

jlong FreeBuffer(JNIEnv*, jclass, jlong ptr)
{
    if (auto* parcel = Buffer(ptr)) {
        *parcel = ParcelBuffer{};
    }
    return 0;  // The data buffer owns no ashmem.
}

jint DataSize(jlong ptr) { return Buffer(ptr) ? Buffer(ptr)->DataSize() : 0; }
jint DataPosition(jlong ptr) { return Buffer(ptr) ? Buffer(ptr)->position : 0; }
jint DataCapacity(jlong ptr) { return Buffer(ptr) ? Buffer(ptr)->bytes.capacity() : 0; }
jint DataAvail(jlong ptr) { return DataSize(ptr) - DataPosition(ptr); }

void SetDataPosition(jlong ptr, jint position)
{
    if (auto* parcel = Buffer(ptr); parcel && position >= 0) {
        parcel->position = static_cast<size_t>(position);
    }
}

jlong SetDataSize(JNIEnv* env, jclass, jlong ptr, jint size)
{
    auto* parcel = Buffer(ptr);
    if (size < 0) {
        BadRange(env);
    } else if (parcel) {
        try {
            const auto length = static_cast<size_t>(size);
            parcel->EnsureCapacity(length);
            parcel->bytes.resize(length);
            parcel->position = std::min(parcel->position, length);
            if (parcel->workSourceOffset &&
                (*parcel->workSourceOffset > length || length - *parcel->workSourceOffset < sizeof(jint))) {
                parcel->workSourceOffset.reset();
            }
        } catch (const std::bad_alloc&) {
            NoMemory(env);
        }
    }
    return 0;
}

void SetDataCapacity(JNIEnv* env, jclass, jlong ptr, jint capacity)
{
    auto* parcel = Buffer(ptr);
    if (capacity < 0) {
        BadRange(env);
    } else if (parcel) {
        try {
            parcel->EnsureCapacity(static_cast<size_t>(capacity));
        } catch (const std::bad_alloc&) {
            NoMemory(env);
        }
    }
}

void WriteString16(JNIEnv* env, jclass, jlong ptr, jstring value)
{
    auto* parcel = Buffer(ptr);
    if (!parcel) {
        return;
    }
    if (!value) {
        WriteSequence(env, *parcel, -1, nullptr, 0, 0);
        return;
    }
    const jsize count = env->GetStringLength(value);
    if (const jchar* chars = env->GetStringChars(value, nullptr)) {
        WriteSequence(env, *parcel, count, chars, static_cast<size_t>(count) * sizeof(jchar), sizeof(jchar));
        env->ReleaseStringChars(value, chars);
    }
}

jstring ReadString16(JNIEnv* env, jclass, jlong ptr)
{
    auto* parcel = Buffer(ptr);
    jint count = 0;
    const auto* payload = parcel ? ReadSequence(*parcel, count, sizeof(jchar), sizeof(jchar)) : nullptr;
    if (!payload) {
        return nullptr;
    }
    // A raw append or an explicit seek can place UTF-16 at an unaligned offset.
    try {
        std::vector<jchar> chars(static_cast<size_t>(count) + 1);
        std::memcpy(chars.data(), payload, static_cast<size_t>(count) * sizeof(jchar));
        return env->NewString(chars.data(), count);
    } catch (const std::bad_alloc&) {
        NoMemory(env);
        return nullptr;
    }
}

void WriteString8(JNIEnv* env, jclass, jlong ptr, jstring value)
{
    auto* parcel = Buffer(ptr);
    if (!parcel) {
        return;
    }
    if (!value) {
        WriteSequence(env, *parcel, -1, nullptr, 0, 0);
        return;
    }
    const jsize count = env->GetStringUTFLength(value);
    if (const char* chars = env->GetStringUTFChars(value, nullptr)) {
        WriteSequence(env, *parcel, count, chars, count, 1);
        env->ReleaseStringUTFChars(value, chars);
    }
}

bool ValidModifiedUtf8(const uint8_t* str, size_t length)
{
    for (size_t i = 0; i < length;) {
        const uint8_t lead = str[i++];
        if (lead > 0 && lead < 0x80) {
            continue;
        }
        if (lead == 0xc0 && i < length && str[i] == 0x80) {
            ++i;
            continue;
        }
        size_t extra;
        if (lead >= 0xc2 && lead <= 0xdf) {
            extra = 1;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            extra = 2;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            extra = 3;
        } else {
            return false;
        }
        if (extra > length - i || (lead == 0xe0 && str[i] < 0xa0) ||
            (lead == 0xf0 && str[i] < 0x90) || (lead == 0xf4 && str[i] >= 0x90)) {
            return false;
        }
        for (size_t end = i + extra; i < end; ++i) {
            if ((str[i] & 0xc0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

jstring ReadString8(JNIEnv* env, jclass, jlong ptr)
{
    auto* parcel = Buffer(ptr);
    jint count = 0;
    const auto* payload = parcel ? ReadSequence(*parcel, count, 1, 1) : nullptr;
    if (!payload || !ValidModifiedUtf8(payload, static_cast<size_t>(count))) {
        return nullptr;
    }
    return env->NewStringUTF(reinterpret_cast<const char*>(payload));
}

bool ArrayRange(JNIEnv* env, jbyteArray array, jint offset, jint length)
{
    if (!array) {
        Throw(env, "java/lang/NullPointerException", "Missing Parcel byte array");
        return false;
    }
    const jsize size = env->GetArrayLength(array);
    if (offset < 0 || length < 0 || offset > size || length > size - offset) {
        BadRange(env);
        return false;
    }
    return true;
}

void WriteByteArray(JNIEnv* env, jclass, jlong ptr, jbyteArray source, jint offset, jint length)
{
    if (auto* parcel = Buffer(ptr); parcel && ArrayRange(env, source, offset, length)) {
        if (length == 0) {
            WriteSequence(env, *parcel, 0, nullptr, 0, 0);
        } else if (jbyte* bytes = env->GetByteArrayElements(source, nullptr)) {
            WriteSequence(env, *parcel, length, bytes + offset, length, 0);
            env->ReleaseByteArrayElements(source, bytes, JNI_ABORT);
        }
    }
}

jbyteArray CreateByteArray(JNIEnv* env, jclass, jlong ptr)
{
    auto* parcel = Buffer(ptr);
    jint length = 0;
    const auto* payload = parcel ? ReadSequence(*parcel, length, 1, 0) : nullptr;
    if (!payload) {
        return nullptr;
    }
    jbyteArray result = env->NewByteArray(length);
    if (result && length != 0) {
        env->SetByteArrayRegion(result, 0, length, reinterpret_cast<const jbyte*>(payload));
    }
    return result;
}

jboolean ReadByteArray(JNIEnv* env, jclass, jlong ptr, jbyteArray dest, jint expected)
{
    auto* parcel = Buffer(ptr);
    if (!parcel || !ArrayRange(env, dest, 0, expected)) {
        return JNI_FALSE;
    }
    const auto* header = parcel->Read(sizeof(jint));
    jint length = -1;
    if (header) {
        std::memcpy(&length, header, sizeof(length));
    }
    if (length != expected) {
        return JNI_FALSE;
    }
    const auto* payload = parcel->Read(Pad4(static_cast<size_t>(length)));
    if (!payload) {
        return JNI_FALSE;
    }
    if (length != 0) {
        env->SetByteArrayRegion(dest, 0, length, reinterpret_cast<const jbyte*>(payload));
    }
    return env->ExceptionCheck() ? JNI_FALSE : JNI_TRUE;
}

jbyteArray Marshall(JNIEnv* env, jclass, jlong ptr)
{
    auto* parcel = Buffer(ptr);
    if (!parcel) {
        return nullptr;
    }
    jbyteArray result = env->NewByteArray(static_cast<jsize>(parcel->DataSize()));
    if (result && !parcel->bytes.empty()) {
        env->SetByteArrayRegion(result, 0, parcel->bytes.size(),
                                reinterpret_cast<const jbyte*>(parcel->bytes.data()));
    }
    return result;
}

jlong Unmarshall(JNIEnv* env, jclass, jlong ptr, jbyteArray source, jint offset, jint length)
{
    if (auto* parcel = Buffer(ptr); parcel && ArrayRange(env, source, offset, length)) {
        ParcelBuffer loaded;
        loaded.allowFds = parcel->allowFds;
        if (length > 0) {
            if (auto* dest = WriteSpace(env, loaded, Pad4(static_cast<size_t>(length)))) {
                env->GetByteArrayRegion(source, offset, length, reinterpret_cast<jbyte*>(dest));
            }
        }
        if (!env->ExceptionCheck()) {
            *parcel = std::move(loaded);
        }
    }
    return 0;
}

jlong AppendFrom(JNIEnv* env, jclass, jlong dest, jlong src, jint offset, jint length)
{
    auto* to = Buffer(dest);
    const auto* from = Buffer(src);
    if (!to || !from || length == 0) {
        return 0;
    }
    if (offset < 0 || length < 0 || static_cast<size_t>(offset) > from->bytes.size() ||
        static_cast<size_t>(length) > from->bytes.size() - static_cast<size_t>(offset)) {
        BadRange(env);
        return 0;
    }
    if (auto* target = WriteSpace(env, *to, static_cast<size_t>(length))) {
        std::memmove(target, from->bytes.data() + offset, static_cast<size_t>(length));
    }
    return 0;
}

constexpr jint SystemHeader = 0x53595354; // B_PACK_CHARS('S', 'Y', 'S', 'T')
constexpr jint GatherStrictViolations = std::numeric_limits<jint>::min();

void WriteInterfaceToken(JNIEnv* env, jclass, jlong ptr, jstring descriptor)
{
    auto* parcel = Buffer(ptr);
    if (!parcel || !descriptor) {
        Throw(env, "java/lang/NullPointerException", "Missing Binder interface descriptor");
        return;
    }
    const auto count = env->GetStringLength(descriptor);
    const jchar* chars = env->GetStringChars(descriptor, nullptr);
    if (!chars) {
        return;
    }
    const size_t size = static_cast<size_t>(count) * sizeof(jchar);
    const size_t padded = Pad4(size + sizeof(jchar));
    const size_t workSource = parcel->position + sizeof(jint);
    const jint header[] = {
        frameworkBinderThread.strictPolicy | GatherStrictViolations,
        frameworkBinderThread.propagateWorkSource ? frameworkBinderThread.workSource : -1,
        SystemHeader, count,
    };
    if (auto* out = WriteSpace(env, *parcel, sizeof(header) + padded)) {
        std::memcpy(out, header, sizeof(header));
        std::memcpy(out + sizeof(header), chars, size);
        std::memset(out + sizeof(header) + size, 0, padded - size);
        if (!parcel->workSourceOffset) {
            parcel->workSourceOffset = workSource;
        }
    }
    env->ReleaseStringChars(descriptor, chars);
}

void EnforceInterface(JNIEnv* env, jclass, jlong ptr, jstring descriptor)
{
    auto* parcel = Buffer(ptr);
    if (!parcel || !descriptor) {
        Throw(env, "java/lang/SecurityException", "Missing Binder interface descriptor");
        return;
    }
    const size_t workSource = parcel->position + sizeof(jint);
    jint header[3];
    const auto* data = parcel->Read(sizeof(header));
    if (!data) {
        Throw(env, "java/lang/SecurityException", "Incomplete Binder request header");
        return;
    }
    std::memcpy(header, data, sizeof(header));
    jint count = 0;
    const auto* token = ReadSequence(*parcel, count, sizeof(jchar), sizeof(jchar));
    if (header[2] != SystemHeader || !token || env->GetStringLength(descriptor) != count) {
        Throw(env, "java/lang/SecurityException", "Binder interface descriptor did not match");
        return;
    }
    const jchar* expected = env->GetStringChars(descriptor, nullptr);
    if (!expected) {
        return;
    }
    const bool equal = std::memcmp(token, expected, count * sizeof(jchar)) == 0;
    env->ReleaseStringChars(descriptor, expected);
    if (!equal) {
        Throw(env, "java/lang/SecurityException", "Binder interface descriptor did not match");
        return;
    }
    if (!parcel->workSourceOffset) {
        parcel->workSourceOffset = workSource;
    }
    if (frameworkBinderThread.active) {
        frameworkBinderThread.workSource = header[1];
        frameworkBinderThread.propagateWorkSource = false;
        ApplyFrameworkStrictPolicy(env, (frameworkBinderThread.flags & 1) ? 0 : header[0]);
    }
}

uint8_t* WorkSourceField(ParcelBuffer* parcel)
{
    if (!parcel || !parcel->workSourceOffset) {
        return nullptr;
    }
    const size_t offset = *parcel->workSourceOffset;
    if (offset > parcel->bytes.size() || sizeof(jint) > parcel->bytes.size() - offset) {
        return nullptr;
    }
    return parcel->bytes.data() + offset;
}

jint ReadWorkSource(jlong ptr)
{
    jint value = -1;
    if (auto* field = WorkSourceField(Buffer(ptr))) {
        std::memcpy(&value, field, sizeof(value));
    }
    return value;
}

jboolean ReplaceWorkSource(jlong ptr, jint value)
{
    if (auto* field = WorkSourceField(Buffer(ptr))) {
        std::memcpy(field, &value, sizeof(value));
        return JNI_TRUE;
    }
    return JNI_FALSE;
}

jboolean PushAllowFds(jlong ptr, jboolean allow)
{
    if (auto* parcel = Buffer(ptr)) {
        const bool previous = parcel->allowFds;
        // An inner caller cannot re-enable FDs disabled by its outer scope.
        parcel->allowFds = previous && allow == JNI_TRUE;
        return previous ? JNI_TRUE : JNI_FALSE;
    }
    return JNI_TRUE;
}

void RestoreAllowFds(jlong ptr, jboolean previous)
{
    if (auto* parcel = Buffer(ptr)) {
        parcel->allowFds = previous == JNI_TRUE;
    }
}

// Object and FD encoding are outside this byte-only Parcel.
jboolean HasFileDescriptors(jlong) { return JNI_FALSE; }
jlong BlobAshmemSize(jlong) { return 0; }

}  // namespace

FrameworkParcel* GetFrameworkParcel(JNIEnv* env, jobject parcel)
{
    return parcel ? Buffer(env->GetLongField(parcel, parcelPointerField)) : nullptr;
}

jstring ReadFrameworkParcelString16(JNIEnv* env, FrameworkParcel& parcel)
{
    return ReadString16(env, nullptr, static_cast<jlong>(reinterpret_cast<intptr_t>(&parcel)));
}

bool RegisterFrameworkParcel(JNIEnv* env)
{
    const JNINativeMethod methods[] = {
        {"nativeCreate", "()J", reinterpret_cast<void*>(Create)},
        {"nativeDestroy", "(J)V", reinterpret_cast<void*>(Destroy)},
        {"nativeFreeBuffer", "(J)J", reinterpret_cast<void*>(FreeBuffer)},
        {"nativeDataSize", "(J)I", reinterpret_cast<void*>(DataSize)},
        {"nativeDataPosition", "(J)I", reinterpret_cast<void*>(DataPosition)},
        {"nativeDataCapacity", "(J)I", reinterpret_cast<void*>(DataCapacity)},
        {"nativeDataAvail", "(J)I", reinterpret_cast<void*>(DataAvail)},
        {"nativeSetDataPosition", "(JI)V", reinterpret_cast<void*>(SetDataPosition)},
        {"nativeSetDataSize", "(JI)J", reinterpret_cast<void*>(SetDataSize)},
        {"nativeSetDataCapacity", "(JI)V", reinterpret_cast<void*>(SetDataCapacity)},
        {"nativeWriteInt", "(JI)V", reinterpret_cast<void*>(WriteScalar<jint>)},
        {"nativeWriteLong", "(JJ)V", reinterpret_cast<void*>(WriteScalar<jlong>)},
        {"nativeWriteFloat", "(JF)V", reinterpret_cast<void*>(WriteScalar<jfloat>)},
        {"nativeWriteDouble", "(JD)V", reinterpret_cast<void*>(WriteScalar<jdouble>)},
        {"nativeReadInt", "(J)I", reinterpret_cast<void*>(ReadScalar<jint>)},
        {"nativeReadLong", "(J)J", reinterpret_cast<void*>(ReadScalar<jlong>)},
        {"nativeReadFloat", "(J)F", reinterpret_cast<void*>(ReadScalar<jfloat>)},
        {"nativeReadDouble", "(J)D", reinterpret_cast<void*>(ReadScalar<jdouble>)},
        {"nativeWriteString8", "(JLjava/lang/String;)V", reinterpret_cast<void*>(WriteString8)},
        {"nativeWriteString16", "(JLjava/lang/String;)V", reinterpret_cast<void*>(WriteString16)},
        {"nativeReadString8", "(J)Ljava/lang/String;", reinterpret_cast<void*>(ReadString8)},
        {"nativeReadString16", "(J)Ljava/lang/String;", reinterpret_cast<void*>(ReadString16)},
        {"nativeWriteByteArray", "(J[BII)V", reinterpret_cast<void*>(WriteByteArray)},
        {"nativeCreateByteArray", "(J)[B", reinterpret_cast<void*>(CreateByteArray)},
        {"nativeReadByteArray", "(J[BI)Z", reinterpret_cast<void*>(ReadByteArray)},
        {"nativeMarshall", "(J)[B", reinterpret_cast<void*>(Marshall)},
        {"nativeUnmarshall", "(J[BII)J", reinterpret_cast<void*>(Unmarshall)},
        {"nativeAppendFrom", "(JJII)J", reinterpret_cast<void*>(AppendFrom)},
        {"nativePushAllowFds", "(JZ)Z", reinterpret_cast<void*>(PushAllowFds)},
        {"nativeRestoreAllowFds", "(JZ)V", reinterpret_cast<void*>(RestoreAllowFds)},
        {"nativeHasFileDescriptors", "(J)Z", reinterpret_cast<void*>(HasFileDescriptors)},
        {"nativeGetBlobAshmemSize", "(J)J", reinterpret_cast<void*>(BlobAshmemSize)},
        {"nativeWriteInterfaceToken", "(JLjava/lang/String;)V", reinterpret_cast<void*>(WriteInterfaceToken)},
        {"nativeEnforceInterface", "(JLjava/lang/String;)V", reinterpret_cast<void*>(EnforceInterface)},
        {"nativeReadCallingWorkSourceUid", "(J)I", reinterpret_cast<void*>(ReadWorkSource)},
        {"nativeReplaceCallingWorkSourceUid", "(JI)Z", reinterpret_cast<void*>(ReplaceWorkSource)},
    };
    jclass parcel = env->FindClass("android/os/Parcel");
    if (!parcel) {
        return false;
    }
    const jint status = env->RegisterNatives(parcel, methods, sizeof(methods) / sizeof(methods[0]));
    if (status == JNI_OK) {
        parcelPointerField = env->GetFieldID(parcel, "mNativePtr", "J");
    }
    env->DeleteLocalRef(parcel);
    return parcelPointerField != nullptr && !env->ExceptionCheck();
}

