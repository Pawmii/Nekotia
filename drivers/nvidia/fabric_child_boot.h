#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Actual private prepublication empty Fabric NVOC child. The real class
// policy/defaults remain unchanged; no fabric operation or owner is exposed.
int neko_nv_fabric_child_boot_check(void);
int neko_nv_fabric_child_boot_clean(void);

enum NekoNvFabricChildFault {
    NEKO_NV_FABRIC_OBJECT = 1,
    NEKO_NV_FABRIC_LIST_LOCK,
    NEKO_NV_FABRIC_IMPORT_LOCK,
    NEKO_NV_FABRIC_UNIMPORT_LOCK,
    NEKO_NV_FABRIC_IMPORT_MODULE_LOCK,
    NEKO_NV_FABRIC_MULTICAST_MODULE_LOCK,
    NEKO_NV_FABRIC_MULTICAST_CACHE_LOCK
};
struct Fabric;
int neko_nv_fabric_child_object_fault(const void *parent);
int neko_nv_fabric_child_lock_fault(const struct Fabric *child, uint32_t site);
// Internal observation of the real constructor's exact empty storage/lock
// prefix, implemented in the matching native source with private access.
int neko_nv_fabric_child_storage_is(const struct Fabric *child, uint32_t locks);

#ifdef __cplusplus
}
#endif
