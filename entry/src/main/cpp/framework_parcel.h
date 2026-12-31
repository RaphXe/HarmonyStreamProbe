#pragma once

#include "jni.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

struct FrameworkParcel {
    static constexpr size_t MaxSize = std::numeric_limits<jint>::max();

    std::vector<uint8_t> bytes;
    size_t position = 0;
    bool allowFds = true;
    std::optional<size_t> workSourceOffset;

    size_t DataSize() const { return std::max(position, bytes.size()); }

    void EnsureCapacity(size_t required)
    {
        const size_t capacity = bytes.capacity();
        if (required > capacity) {
            bytes.reserve(std::max(required, std::min(MaxSize, capacity + capacity / 2)));
        }
    }

    const uint8_t* Read(size_t length)
    {
        if (position > bytes.size() || length > bytes.size() - position || bytes.empty()) {
            return nullptr;
        }
        const uint8_t* data = bytes.data() + position;
        position += length;
        return data;
    }
};

struct FrameworkBinderThread {
    jint strictPolicy = 0;
    jint workSource = -1;
    bool propagateWorkSource = false;
    bool active = false;
    jint flags = 0;
    std::optional<jint> callingPid;
    std::optional<jint> callingUid;
};

extern thread_local FrameworkBinderThread frameworkBinderThread;

FrameworkParcel* GetFrameworkParcel(JNIEnv* env, jobject parcel);
jstring ReadFrameworkParcelString16(JNIEnv* env, FrameworkParcel& parcel);
void ApplyFrameworkStrictPolicy(JNIEnv* env, jint policy);
bool RegisterFrameworkBinderTransactions(JNIEnv* env, jclass binder);

