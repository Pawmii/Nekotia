#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Native CPU-only pin provider. The token is an opaque private kernel
// cookie, NOT a pointer, PFN, Linux page array, client grant or DMA address.
// No raw registration/import or user-visible handle is supported here.
#define NEKO_NV_USER_PIN_MAX_PAGES 256u
enum NekoNvUserPinResult {
    NEKO_NV_USER_PIN_OK,
    NEKO_NV_USER_PIN_INVALID,
    NEKO_NV_USER_PIN_DENIED,
    NEKO_NV_USER_PIN_NOT_MAPPED,
    NEKO_NV_USER_PIN_LIMIT,
    NEKO_NV_USER_PIN_NO_MEMORY,
    NEKO_NV_USER_PIN_STALE,
    NEKO_NV_USER_PIN_BUSY,
    NEKO_NV_USER_PIN_CONTEXT
};
enum NekoNvUserPinResult neko_nv_user_pages_lock(uint64_t address, uint64_t pages,
                                                uint32_t flags, void **token);
enum NekoNvUserPinResult neko_nv_user_pages_unlock(uint64_t pages, void *token, uint32_t flags);
// Internal fixture-only metadata check; never returns a native lease/PFN.
int neko_nv_user_pages_inspect(void *token, uint32_t pages, uint32_t flags);
int neko_nv_user_pages_fixture(uint64_t address, uint32_t mode);
int neko_nv_user_pages_idle(void);
// Synchronous no-GPU integration fixture. arg = actual page-aligned own VA
// | mode (0 writable private, 1 read-only private, 2 missing or foreign).
// Caller additionally gates this command on the signed integration boot and
// no physical supported adapter. No persistent test token crosses the call.
int64_t neko_nv_user_pages_check(uint64_t arg);
#ifdef __cplusplus
}
#endif
