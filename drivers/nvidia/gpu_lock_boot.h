#pragma once
#include <stdint.h>

// Private, serialized native startup phase only. The derivative retains
// the real pinned rmGpuLockInfoInit/Destroy and all per-GPU lock routines.
// No GPU lock acquisition, OBJSYS, client or device admission occurs here.
enum NekoNvGpuLockAllocSite {
    NEKO_NV_GPU_LOCK_SPIN = 1,
    NEKO_NV_GPU_LOCK_ALLOC_SEM
};

#ifdef __cplusplus
extern "C" {
#endif
// Inert except the exact private fixture thread/site.
int neko_nv_gpu_lock_alloc_fault(uint32_t site);
// Read-only actual singleton state, under serialized loader ownership.
int neko_nv_gpu_lock_native_idle(void);
int neko_nv_gpu_lock_native_empty_ready(void);
// The base cannot retire if an actual lock owner or a failed, unverified
// fixture allocation remains. A failed diagnostic is never readiness.
int neko_nv_gpu_lock_boot_clean(void);
int neko_nv_gpu_lock_boot_check(void);
#ifdef __cplusplus
}
#endif
