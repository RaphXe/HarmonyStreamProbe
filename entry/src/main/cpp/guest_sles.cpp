#include <SLES/OpenSLES.h>

// Android API 9 extension identifiers (AOSP frameworks/wilhelm/src/OpenSLES_IID.cpp).
// Preserve interface negotiation. An engine without the Android extensions can
// reject a required interface or offer the standard queue when it is optional.
namespace {
constexpr SLInterfaceID_ config = {0x89f6a7e0, 0xbeac, 0x11df, 0x8b5c, {0,2,0xa5,0xd5,0xc5,0x1b}};
constexpr SLInterfaceID_ queue = {0x198e4940, 0xc5d7, 0x11df, 0xa2a6, {0,2,0xa5,0xd5,0xc5,0x1b}};
}
extern "C" {
extern const SLInterfaceID SL_IID_ANDROIDCONFIGURATION = &config;
extern const SLInterfaceID SL_IID_ANDROIDSIMPLEBUFFERQUEUE = &queue;
}
