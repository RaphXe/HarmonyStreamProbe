#include <napi/native_api.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>

#include <sstream>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>
#include <vector>

namespace {
napi_value QueryHevc(napi_env env, napi_callback_info)
{
    auto* cap = OH_AVCodec_GetCapabilityByCategory("video/hevc", false, HARDWARE);
    std::ostringstream result;
    if (!cap) {
        result << "未查到 HEVC 硬件解码器";
    } else {
        const char* name = OH_AVCapability_GetName(cap);
        result << "HEVC 硬件解码器 " << (name ? name : "未知")
               << "\n2400×1080 / 30fps " << (OH_AVCapability_AreVideoSizeAndFrameRateSupported(cap, 2400, 1080, 30) ? "支持" : "不支持")
               << "\n2400×1080 / 60fps " << (OH_AVCapability_AreVideoSizeAndFrameRateSupported(cap, 2400, 1080, 60) ? "支持" : "不支持")
               << "\n低时延能力 " << (OH_AVCapability_IsFeatureSupported(cap, VIDEO_LOW_LATENCY) ? "支持" : "未报告");
    }
    const std::string message = result.str();
    napi_value value = nullptr;
    if (napi_create_string_utf8(env, message.c_str(), message.size(), &value) != napi_ok) {
        napi_throw_error(env, nullptr, "HEVC capability result conversion failed");
    }
    return value;
}

napi_value GuestProcessAlive(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value args[1] = {};
    int32_t pid = 0;
    napi_value result = nullptr;
    bool alive = false;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok && count == 1 &&
        napi_get_value_int32(env, args[0], &pid) == napi_ok && pid > 0) {
        alive = kill(pid, 0) == 0 || errno == EPERM;
    }
    napi_get_boolean(env, alive, &result);
    return result;
}

int imeSocket = -1;
int32_t imePid = 0;
constexpr size_t ImePacketLimit = 16384;
void CloseImeSocket() { if (imeSocket >= 0) close(imeSocket); imeSocket = -1; imePid = 0; }
napi_value Boolean(napi_env env, bool value) { napi_value result; napi_get_boolean(env, value, &result); return result; }
bool ReadString(napi_env env, napi_value value, std::string& text, size_t limit) {
    size_t length = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &length) != napi_ok || length > limit) return false;
    std::vector<char> bytes(length + 1);
    if (napi_get_value_string_utf8(env, value, bytes.data(), bytes.size(), &length) != napi_ok) return false;
    text.assign(bytes.data(), length);
    return true;
}
napi_value ConnectGuestIme(napi_env env, napi_callback_info info) {
    size_t count = 2; napi_value args[2]{}; int32_t pid = 0; std::string path;
    sockaddr_un address{};
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 2 ||
        !ReadString(env, args[0], path, sizeof(address.sun_path) - 1) ||
        napi_get_value_int32(env, args[1], &pid) != napi_ok || pid <= 0) return Boolean(env, false);
    if (imeSocket >= 0 && imePid == pid) return Boolean(env, true);
    CloseImeSocket();
    const std::string suffix = "/a2oh-cloud-probe/guest-ime-" + std::to_string(pid);
    if (path.size() < suffix.size() || path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0 ||
        path.find("/data/storage/") != 0 || path.find("..") != std::string::npos) return Boolean(env, false);
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    imeSocket = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (imeSocket < 0 || connect(imeSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        CloseImeSocket(); return Boolean(env, false);
    }
    ucred peer{}; socklen_t size = sizeof(peer);
    if (getsockopt(imeSocket, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != getuid() || peer.pid != pid) {
        CloseImeSocket(); return Boolean(env, false);
    }
    imePid = pid;
    return Boolean(env, true);
}
napi_value SendGuestIme(napi_env env, napi_callback_info info) {
    size_t count = 1; napi_value args[1]{}; std::string payload;
    if (imeSocket < 0 || napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 1 ||
        !ReadString(env, args[0], payload, ImePacketLimit) || payload.empty()) return Boolean(env, false);
    ssize_t size = send(imeSocket, payload.data(), payload.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) CloseImeSocket();
    return Boolean(env, size == ssize_t(payload.size()));
}
napi_value ReadGuestIme(napi_env env, napi_callback_info) {
    napi_value result; napi_get_undefined(env, &result);
    if (imeSocket < 0) return result;
    char data[ImePacketLimit];
    ssize_t size = recv(imeSocket, data, sizeof(data), MSG_DONTWAIT | MSG_TRUNC);
    if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) CloseImeSocket();
    if (size > 0 && size <= ssize_t(sizeof(data))) napi_create_string_utf8(env, data, size, &result);
    return result;
}
napi_value CloseGuestIme(napi_env env, napi_callback_info) {
    CloseImeSocket(); napi_value result; napi_get_undefined(env, &result); return result;
}

#include <AbilityKit/native_child_process.h>
#include <IPCKit/ipc_cremote_object.h>
#include <IPCKit/ipc_cparcel.h>
#include <native_window/external_window.h>
#include <hilog/log.h>
#include <mutex>
#include <cstdlib>

namespace {
int32_t launchPid = 0;
std::mutex launchLock;
OHIPCParcel* request = nullptr;

void Started(int error, OHIPCRemoteProxy* proxy) {
    int status = error;
    int32_t child = 0;
    std::lock_guard<std::mutex> guard(launchLock);
    auto* reply = OH_IPCParcel_Create();
    if (!status && proxy && request && reply) {
        status = OH_IPCRemoteProxy_SendRequest(proxy, 1, request, reply, nullptr);
        if (!status) status = OH_IPCParcel_ReadInt32(reply, &child);
    }
    OH_LOG_Print(LOG_APP,LOG_INFO,0,"StreamProbe","CLOUD_WINDOW_TRANSFER status=%{public}d child=%{public}d",status,child>0);
    launchPid = status == 0 && child > 0 ? child : -1;
    if (reply) OH_IPCParcel_Destroy(reply);
    if (proxy) OH_IPCRemoteProxy_Destroy(proxy);
    if (request) OH_IPCParcel_Destroy(request);
    request = nullptr;
}

napi_value StartCloudSurface(napi_env env, napi_callback_info info) {
    size_t count = 2;
    napi_value args[2]{};
    std::string id, root;
    if (napi_get_cb_info(env,info,&count,args,nullptr,nullptr) != napi_ok || count != 2 ||
        !ReadString(env,args[0],id,24) || !ReadString(env,args[1],root,512)) return Boolean(env,false);
    std::lock_guard<std::mutex> guard(launchLock);
    if (request) return Boolean(env,false);
    launchPid = 0;
    OHNativeWindow* window = nullptr;
    int rc = OH_NativeWindow_CreateNativeWindowFromSurfaceId(std::strtoull(id.c_str(),nullptr,10),&window);
    if (rc || !window) return Boolean(env,false);
    request = OH_IPCParcel_Create();
    rc = request ? OH_IPCParcel_WriteString(request,root.c_str()) : -1;
    if (!rc) rc = OH_NativeWindow_WriteToParcel(window,request);
    OH_NativeWindow_DestroyNativeWindow(window);
    if (!rc) rc = OH_Ability_CreateNativeChildProcess("liba2ohprobe_runner.so",Started);
    if (rc && request) { OH_IPCParcel_Destroy(request); request=nullptr; }
    OH_LOG_Print(LOG_APP,LOG_INFO,0,"StreamProbe","CLOUD_WINDOW_LAUNCH rc=%{public}d",rc);
    return Boolean(env,!rc);
}

// 0 means the process callback is outstanding. Never block the ArkUI thread on IPC.
napi_value CloudSurfacePid(napi_env env, napi_callback_info) {
    std::lock_guard<std::mutex> guard(launchLock);
    napi_value result;
    napi_create_int32(env, launchPid, &result);
    return result;
}
}

napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor methods[] = {
        {"startCloudSurface", nullptr, StartCloudSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cloudSurfacePid", nullptr, CloudSurfacePid, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"queryHevc", nullptr, QueryHevc, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"guestProcessAlive", nullptr, GuestProcessAlive, nullptr, nullptr, nullptr, napi_default, nullptr}
        ,{"connectGuestIme", nullptr, ConnectGuestIme, nullptr, nullptr, nullptr, napi_default, nullptr}
        ,{"sendGuestIme", nullptr, SendGuestIme, nullptr, nullptr, nullptr, napi_default, nullptr}
        ,{"readGuestIme", nullptr, ReadGuestIme, nullptr, nullptr, nullptr, napi_default, nullptr}
        ,{"closeGuestIme", nullptr, CloseGuestIme, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    if (napi_define_properties(env, exports, sizeof(methods) / sizeof(methods[0]), methods) != napi_ok) {
        return nullptr;
    }
    return exports;
}

napi_module module {1, 0, nullptr, Init, "streamprobe", nullptr, {nullptr}};
}  // namespace

extern "C" __attribute__((constructor)) void RegisterStreamProbe()
{
    napi_module_register(&module);
}
