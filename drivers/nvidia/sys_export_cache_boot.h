#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Actual typed cache storage only; private prepublication fixture. No
// OBJSYS construction, export entry, pointer, client handle or permission.
int neko_nv_sys_export_cache_fixture_allowed(void);
int neko_nv_sys_export_cache_alloc_fault(void);
int neko_nv_sys_export_cache_fixture_cold(void);
int neko_nv_sys_export_cache_fixture_live(void);
uint32_t neko_nv_sys_export_cache_fixture_init(void);
int neko_nv_sys_export_cache_fixture_duplicate(void);
int neko_nv_sys_export_cache_fixture_lock_check(void);
int neko_nv_sys_export_cache_fixture_free(void);
int neko_nv_sys_export_cache_boot_check(void);
int neko_nv_sys_export_cache_boot_clean(void);

#ifdef __cplusplus
}
#endif
