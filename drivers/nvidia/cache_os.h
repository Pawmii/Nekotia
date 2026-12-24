#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Verifies the pinned x86 whole-cache unsupported status, not execution of
// a cache flush or authorization of a coherent/noncoherent DMA mapping.
int neko_nv_cache_check(void);

#ifdef __cplusplus
}
#endif
