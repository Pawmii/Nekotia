#pragma once
#include <stdint.h>

// Serialized native startup only. No RM API lock acquisition, interface
// initialization, server/client construction or GPU/device admission.
enum NekoNvRmapiLockFaultSite {
    NEKO_NV_RMAPI_LOCK_RW_ALLOC = 1,
    // Exact, documented TLS dynamic ID exhaustion result at the RMAPI site.
    // The private fixture does not exhaust or reset the real TLS namespace.
    NEKO_NV_RMAPI_LOCK_TLS_ID
};

#ifdef __cplusplus
extern "C" {
#endif
int neko_nv_rmapi_lock_fault(uint32_t site);
int neko_nv_rmapi_lock_native_idle(void);
// Private derivative wrappers around the actual static vendor constructor
// and destructor. They are admitted only by the prepublication fixture.
uint32_t neko_nv_rmapi_lock_fixture_init(void);
int neko_nv_rmapi_lock_fixture_free(void);
int neko_nv_rmapi_lock_fixture_cold(void);
int neko_nv_rmapi_lock_fixture_probe(uint32_t aging, int unlocked_copy, uint64_t *id);
int neko_nv_rmapi_lock_boot_clean(void);
int neko_nv_rmapi_lock_boot_check(void);
#ifdef __cplusplus
}
#endif
