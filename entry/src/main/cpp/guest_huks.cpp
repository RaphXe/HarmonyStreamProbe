#include "jni.h"
#include <huks/native_huks_api.h>
#include <huks/native_huks_param.h>
#include <cstdio>
#include <vector>
#include <algorithm>

namespace {
struct Params {
    OH_Huks_ParamSet* set = nullptr;
    ~Params() { OH_Huks_FreeParamSet(&set); }

    bool Build(OH_Huks_Param* items, uint32_t count)
    {
        return OH_Huks_InitParamSet(&set).errorCode == 0 &&
               OH_Huks_AddParams(set, items, count).errorCode == 0 &&
               OH_Huks_BuildParamSet(&set).errorCode == 0;
    }
};

struct Bytes {
    std::vector<uint8_t> data;
    Bytes(JNIEnv* env, jbyteArray source) : data(env->GetArrayLength(source))
    {
        if (!data.empty()) env->GetByteArrayRegion(source, 0, data.size(), reinterpret_cast<jbyte*>(data.data()));
    }
    ~Bytes() { std::fill(data.begin(), data.end(), 0); }
    OH_Huks_Blob Blob() { return {static_cast<uint32_t>(data.size()), data.data()}; }
};

void Fail(JNIEnv* env, const char* stage, int32_t code)
{
    std::printf("CLOUD: HUKS_%s_FAILED code=%d\n", stage, code);
    env->ThrowNew(env->FindClass("java/security/ProviderException"), "HUKS operation failed");
}

jboolean Exists(JNIEnv* env, jclass, jbyteArray name)
{
    Bytes alias(env, name);
    auto id = alias.Blob();
    auto result = OH_Huks_IsKeyItemExist(&id, nullptr);
    if (result.errorCode == OH_HUKS_ERR_CODE_ITEM_NOT_EXIST) return JNI_FALSE;
    if (result.errorCode) Fail(env, "EXISTS", result.errorCode);
    return result.errorCode == 0;
}

void Generate(JNIEnv* env, jclass, jbyteArray name)
{
    Bytes alias(env, name);
    auto id = alias.Blob();
    OH_Huks_Param items[] = {
        {OH_HUKS_TAG_ALGORITHM, {.uint32Param = OH_HUKS_ALG_AES}},
        {OH_HUKS_TAG_KEY_SIZE, {.uint32Param = 256}},
        {OH_HUKS_TAG_PURPOSE, {.uint32Param = OH_HUKS_KEY_PURPOSE_ENCRYPT | OH_HUKS_KEY_PURPOSE_DECRYPT}},
        {OH_HUKS_TAG_BLOCK_MODE, {.uint32Param = OH_HUKS_MODE_GCM}},
        {OH_HUKS_TAG_PADDING, {.uint32Param = OH_HUKS_PADDING_NONE}},
    };
    Params params;
    if (!params.Build(items, std::size(items))) return Fail(env, "PARAMS", -1);
    auto result = OH_Huks_GenerateKeyItem(&id, params.set, nullptr);
    if (result.errorCode) Fail(env, "GENERATE", result.errorCode);
}

void Delete(JNIEnv* env, jclass, jbyteArray name)
{
    Bytes alias(env, name);
    auto id = alias.Blob();
    auto result = OH_Huks_DeleteKeyItem(&id, nullptr);
    if (result.errorCode && result.errorCode != OH_HUKS_ERR_CODE_ITEM_NOT_EXIST)
        Fail(env, "DELETE", result.errorCode);
}

jbyteArray Crypt(JNIEnv* env, jclass, jbyteArray name, jboolean encrypt, jbyteArray iv,
                 jbyteArray associated, jbyteArray input)
{
    Bytes alias(env, name), nonce(env, iv), aad(env, associated), payload(env, input);
    if (env->ExceptionCheck()) return nullptr;
    auto id = alias.Blob();
    auto in = payload.Blob();
    constexpr uint32_t tagSize = 16;
    if (nonce.data.size() != 12 || (!encrypt && in.size < tagSize)) {
        Fail(env, "SIZE", -1);
        return nullptr;
    }
    uint32_t purpose = encrypt ? OH_HUKS_KEY_PURPOSE_ENCRYPT : OH_HUKS_KEY_PURPOSE_DECRYPT;
    OH_Huks_Param items[] = {
        {OH_HUKS_TAG_ALGORITHM, {.uint32Param = OH_HUKS_ALG_AES}},
        {OH_HUKS_TAG_PURPOSE, {.uint32Param = purpose}},
        {OH_HUKS_TAG_BLOCK_MODE, {.uint32Param = OH_HUKS_MODE_GCM}},
        {OH_HUKS_TAG_PADDING, {.uint32Param = OH_HUKS_PADDING_NONE}},
        {OH_HUKS_TAG_NONCE, {.blob = nonce.Blob()}},
        {OH_HUKS_TAG_ASSOCIATED_DATA, {.blob = aad.Blob()}},
        {OH_HUKS_TAG_AE_TAG, {}},
    };
    uint32_t count = 5;
    if (!aad.data.empty()) ++count;
    if (!encrypt) {
        in.size -= tagSize;
        items[count++] = {OH_HUKS_TAG_AE_TAG, {.blob = {tagSize, in.data + in.size}}};
    }
    Params params;
    if (!params.Build(items, count)) {
        Fail(env, "PARAMS", -1);
        return nullptr;
    }
    uint64_t session = 0;
    OH_Huks_Blob handle{sizeof(session), reinterpret_cast<uint8_t*>(&session)};
    std::vector<uint8_t> buffer(in.size + tagSize + 16);
    OH_Huks_Blob out{static_cast<uint32_t>(buffer.size()), buffer.data()};
    auto result = OH_Huks_InitSession(&id, params.set, &handle, nullptr);
    if (result.errorCode) {
        Fail(env, "INIT", result.errorCode);
        return nullptr;
    }
    result = OH_Huks_FinishSession(&handle, params.set, &in, &out);
    jbyteArray value = nullptr;
    if (result.errorCode || out.size != in.size + (encrypt ? tagSize : 0)) {
        OH_Huks_AbortSession(&handle, params.set);
        if (!encrypt && result.errorCode) {
            env->ThrowNew(env->FindClass("javax/crypto/AEADBadTagException"), "HUKS decryption failed");
        } else {
            Fail(env, "FINISH", result.errorCode);
        }
    } else {
        value = env->NewByteArray(out.size);
        if (value && out.size) env->SetByteArrayRegion(value, 0, out.size, reinterpret_cast<jbyte*>(out.data));
    }
    std::fill(buffer.begin(), buffer.end(), 0);
    return value;
}
} // namespace

bool RegisterGuestKeyStore(JNIEnv* env)
{
    JNINativeMethod methods[] = {
        {"exists", "([B)Z", reinterpret_cast<void*>(Exists)},
        {"generate", "([B)V", reinterpret_cast<void*>(Generate)},
        {"removeKey", "([B)V", reinterpret_cast<void*>(Delete)},
        {"crypt", "([BZ[B[B[B)[B", reinterpret_cast<void*>(Crypt)},
    };
    jclass type = env->FindClass("org/example/frameworkprobe/GuestKeyStore");
    if (!type) return false;
    bool ok = env->RegisterNatives(type, methods, std::size(methods)) == JNI_OK;
    env->DeleteLocalRef(type);
    return ok;
}
