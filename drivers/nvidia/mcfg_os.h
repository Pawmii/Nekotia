#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NEKO_NV_MCFG_BYTES 60u
// Exact fixed internal transport of the native boot table service.
enum NekoNvMcfgState {
    NEKO_NV_MCFG_UNKNOWN, NEKO_NV_MCFG_ABSENT, NEKO_NV_MCFG_INVALID,
    NEKO_NV_MCFG_UNSUPPORTED_LAYOUT, NEKO_NV_MCFG_READY
};
uint32_t neko_nv_mcfg_native_state(void);
int neko_nv_mcfg_native_copy(uint8_t *output, uint32_t bytes);
int neko_nv_mcfg_native_check(void);
// These two helpers are used by the exact pinned vendor os_stubs.c
// derivative, keeping every other vendor routine intact.
uint32_t neko_nv_mcfg_os_init(void);
uint32_t neko_nv_mcfg_os_get(uint32_t signature, void **table, uint32_t capacity,
                            uint32_t *required);
// Signed integration check only: 1 actual available copy and contract, 0
// genuine unavailable status and nonmutation, -1 invariant mismatch.
int neko_nv_mcfg_check(void);

#ifdef __cplusplus
}
#endif
