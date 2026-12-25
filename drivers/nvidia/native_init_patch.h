#pragma once
#include <stdint.h>

// Native 620.73.04 derivative: the real allocation routines are unchanged
// except their error ownership and a narrowly scoped integration test hook.
// Hook returns zero outside the private prepublication owner thread.
enum NekoNvInitAllocationSite {
    NEKO_NV_INIT_TLS_ALLOCATOR = 1,
    NEKO_NV_INIT_TLS_PASSIVE_LOCK,
    NEKO_NV_INIT_TLS_ISR_LOCK,
    NEKO_NV_INIT_THREAD_SPIN,
    NEKO_NV_INIT_THREAD_DEFERRED,
    NEKO_NV_INIT_THREAD_CPU_ARRAY,
    NEKO_NV_INIT_THREAD_CPU_NODE,
    NEKO_NV_INIT_NVLOG_MAIN,
    NEKO_NV_INIT_NVLOG_BUFFERS,
    NEKO_NV_INIT_NVLOG_FLUSH,
    NEKO_NV_INIT_DBG_LOCK
};

#ifdef __cplusplus
extern "C" {
#endif
int neko_nv_init_alloc_fault(uint32_t site, uint32_t ordinal);
int neko_nv_init_fixture_allowed(void);

// Read-only, actual internal state from the pinned generated units.
// No pointer or object identity is ever copied to userspace.
uint32_t neko_nv_port_native_refs(void);
uint32_t neko_nv_tls_native_refs(void);
int neko_nv_tls_native_ready(void);
int neko_nv_tls_native_idle(void);
// Private boundary-counter check of the same actual TLS allocation helper.
int neko_nv_tls_native_id_boundary_check(void);
int neko_nv_thread_native_ready(void);
int neko_nv_thread_native_idle(void);
// Raw-only: require the actual exclusive SYS startup receipt, observed
// true owned DB and absence of real entries, never perform a drain.
int neko_nv_thread_native_drain_ready(const void *actual_sys);
int neko_nv_tls_native_entries_empty(const void *actual_sys, uint32_t expected_refs);
int neko_nv_nvlog_native_ready(void);
int neko_nv_nvlog_native_idle(void);
// Separate ordinary signed probe: only the actual same authenticated
// prepublication initializer and SYS-absent private owner can observe
// these empty structures. Never a full-SYS or published unload gate.
int neko_nv_probe_prepublication_owner_context(void);
int neko_nv_tls_probe_entries_empty(uint32_t expected_refs);
int neko_nv_thread_probe_entries_empty(void);
int neko_nv_nvlog_probe_entries_empty(void);
#ifdef __cplusplus
}
#endif
