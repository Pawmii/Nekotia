#pragma once
#include <stdint.h>

// Actual pinned operational-event-log singleton's private allocation
// lifecycle only. No log entry, bind, EventBuffer, notification or GPU.
enum NekoNvOplogAllocSite {
    NEKO_NV_OPLOG_OBJECT = 1,
    NEKO_NV_OPLOG_SPIN,
    NEKO_NV_OPLOG_MUTEX
};

#ifdef __cplusplus
extern "C" {
#endif
int neko_nv_oplog_alloc_fault(uint32_t site);
// Read only under the actual serialized prepublication owner; neither
// observer gives access to or transfers an existing log instance.
int neko_nv_oplog_native_idle(void);
int neko_nv_oplog_native_empty(void);
uint64_t neko_nv_oplog_native_object_size(void);
int neko_nv_oplog_boot_clean(void);
int neko_nv_oplog_boot_check(void);
#ifdef __cplusplus
}
#endif
