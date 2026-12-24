#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Actual private prepublication NVOC child ownership. Nothing is published
// as an OBJSYS or reaches GPU / NBSI discovery or carveout resources.
int neko_nv_sys_child_boot_check(void);
int neko_nv_sys_child_boot_clean(void);

enum NekoNvSysChildFault {
    NEKO_NV_SYSC_PFM_OBJECT = 1,
    NEKO_NV_SYSC_CARVE_OBJECT,
    NEKO_NV_SYSC_CARVE_MUTEX
};
// Exact one-shot checks in the pinned generated allocator and actual
// constructor. Normal vendor calls never consume the private fixture fault.
int neko_nv_sys_child_alloc_fault(const void *parent, uint32_t site);
int neko_nv_sys_child_mutex_fault(const void *child);

#ifdef __cplusplus
}
#endif
