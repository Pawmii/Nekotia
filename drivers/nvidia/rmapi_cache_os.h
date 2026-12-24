#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Digest-pinned native rmapi_cache.c derivative: private ownership/state
// observers of the real mandatory rmapiControlCacheInit/Free stage.
// Empty is not an initialized OBJSYS, enabled RM cache/client or grant.
int neko_nv_rmapi_cache_native_idle(void);
int neko_nv_rmapi_cache_native_empty_owned(void);
int neko_nv_rmapi_cache_native_lock_check(void);

// Single exact call-site allocation refusal for the private root-only
// fixture. Always false outside its admitted thread/context.
int neko_nv_rmapi_cache_alloc_fault(void);
int neko_nv_rmapi_cache_fixture(void);
// Actual cache storage cold AND fixture parent/baseline ownership verified.
// A failed construction can still be clean; uncertain ownership is latched
// until the private registry and full outer allocation baseline are proven.
int neko_nv_rmapi_cache_boot_clean(void);
int neko_nv_rmapi_cache_fixture_status(void);

#ifdef __cplusplus
}
#endif
