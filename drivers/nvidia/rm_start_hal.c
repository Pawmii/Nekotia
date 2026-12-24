// Real NVOC Object -> OBJHALMGR -> OBJHAL ownership, using the exact first
// child *class* of OBJSYS in core/system.c. This private catalog is not a
// system object: no registration, interface setup, GPU or engine state.
#include "core/core.h"
#include "core/hal_mgr.h"
#include "core/hal.h"
#include "nvoc/object.h"
#include "rm_start_hal.h"

static Object *catalog_owner;
static OBJHALMGR *catalog;
static PORT_MUTEX *catalog_lock;

int neko_nv_hal_start(void)
{
    if (catalog_owner || catalog || catalog_lock || !portIsInitialized())
        return 0;
    catalog_lock = portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());
    if (!catalog_lock)
        return 0;
    if (objCreate(&catalog_owner, NVOC_NULL_OBJECT, Object) != NV_OK)
        goto failure;
    Dynamic *child = NULL;
    if (objCreateDynamic(&child, catalog_owner, classInfo(OBJHALMGR)) != NV_OK)
        goto failure;
    catalog = dynamicCast(child, OBJHALMGR);
    if (!catalog)
    {
        objDelete(child);
        goto failure;
    }
    // Create the actual input-specific HAL descriptor using NVIDIA's
    // constructor. It is used ONLY by halmgrGetHalForGpu: no interface
    // descriptors are filled, and no registerHalModule/OBJSYS is fabricated.
    if (halmgrCreateHal(catalog, HAL_IMPL_GA106) != NV_OK)
        goto failure;
    return 1;

failure:
    if (catalog) objDelete(catalog);
    if (catalog_owner) objDelete(catalog_owner);
    if (catalog_lock) portSyncMutexDestroy(catalog_lock);
    catalog = NULL;
    catalog_owner = NULL;
    catalog_lock = NULL;
    return 0;
}

int neko_nv_hal_stop(void)
{
    if (!catalog || !catalog_owner || !catalog_lock)
        return 0;
    // No catalog readers are published before integration bootstrap, and
    // the signed driver refuses unloading while control devices are public.
    objDelete(catalog); // the real manager destructor deletes every HAL child
    catalog = NULL;
    int ok = objGetChild(catalog_owner) == NULL;
    objDelete(catalog_owner);
    catalog_owner = NULL;
    portSyncMutexDestroy(catalog_lock);
    catalog_lock = NULL;
    return ok;
}

static int catalog_match(NvU32 boot42)
{
    NvU32 matched = HAL_IMPL_MAXIMUM;
    return halmgrGetHalForGpu(catalog, 0, boot42, &matched) == NV_OK &&
           matched == HAL_IMPL_GA106;
}

int neko_nv_hal_match_ga106(uint32_t boot42)
{
    if (!catalog || !catalog_lock)
        return 0;
    portSyncMutexAcquire(catalog_lock);
    int ok = catalog_match(boot42);
    portSyncMutexRelease(catalog_lock);
    return ok;
}

int neko_nv_hal_check(void)
{
    if (!catalog || !catalog_owner || !catalog_lock)
        return 0;
    portSyncMutexAcquire(catalog_lock);
    OBJHAL *hal = halmgrGetHal(catalog, HAL_IMPL_GA106);
    Object *catalog_obj = staticCast(catalog, Object);
    int ok = hal && objGetClassId(catalog_owner) == classId(Object) &&
        objGetClassId(catalog) == classId(OBJHALMGR) &&
        dynamicCast(catalog_obj, OBJHALMGR) == catalog &&
        objGetDirectParent(catalog_obj) == catalog_owner &&
        objGetChild(catalog_owner) == catalog_obj &&
        objGetSibling(catalog_obj) == NULL;
    if (hal)
    {
        Object *hal_obj = staticCast(hal, Object);
        ok &= objGetClassId(hal) == classId(OBJHAL) &&
              dynamicCast(hal_obj, OBJHAL) == hal &&
              objGetChild(catalog_obj) == hal_obj &&
              objGetDirectParent(hal_obj) == catalog_obj &&
              objGetSibling(hal_obj) == NULL;
    }
    ok &= halmgrGetHal(catalog, HAL_IMPL_MAXIMUM) == NULL;
    // The following synthetic register values exercise the exact vendor
    // lookup, not an invented GPU attachment. Real probe calls same matcher.
    ok &= catalog_match(0x17600000u) && !catalog_match(0x16600000u) &&
          !catalog_match(0x17f00000u) && !catalog_match(0u);
    portSyncMutexRelease(catalog_lock);
    return ok;
}
