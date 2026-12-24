// Real NVOC Object parent, the exact OBJPFM and CarveoutMgr class
// descriptors in sysChildObjects, and actual generated constructor unwind.
// No OBJSYS, other module children, NBSI discovery, GPU, or carveout heap.
#include "core/core.h"
#include "core/system.h"
#include "nvoc/object.h"
#include "platform/platform.h"
#include "nvacpitypes.h"
#include "platform/nbsi/nbsi_read.h"
#include "gpu/mem_mgr/carveout_mgr.h"
#include "sys_child_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native child fixture requires actual NvPort active and cumulative tracking"
#endif

// Loader-serialized private ownership. Never adopt an unknown child or
// retire an unverified tree. Failure leaves the unverified latch set until
// actual cold counters and all supporting root predicates have been proven.
static Object *fixture_parent;
static OBJPFM *fixture_pfm;
static CarveoutMgr *fixture_carve;
static NvBool fixture_unverified;
static NvU64 fault_thread;
static NvU32 fault_site, fault_hits;

static int parent_ready(void)
{
    return neko_nv_init_fixture_allowed() && neko_nv_can_sleep() &&
           neko_nv_port_base_check() && neko_nv_log_sink_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
           neko_nv_registry_boot_clean() && neko_nv_tls_native_idle() &&
           neko_nv_thread_native_idle() && !SYS_GET_INSTANCE();
}

static int tree_empty(void)
{
    return !fixture_parent && !fixture_pfm && !fixture_carve &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           !fault_site && !fault_hits;
}

int neko_nv_sys_child_boot_clean(void)
{
    return !fixture_unverified && tree_empty();
}

static int parent_identity(void)
{
    Object *p = fixture_parent;
    return p && objGetClassId(p) == classId(Object) &&
           objGetClassInfo(p) == classInfo(Object) &&
           !objGetDirectParent(p) && !objGetSibling(p) && !objEventBus(p);
}

static int pfm_defaults(void)
{
    OBJPFM *p = fixture_pfm;
    if (!p || objGetClassId(p) != classId(OBJPFM) ||
        objGetClassInfo(p) != classInfo(OBJPFM) ||
        dynamicCast(staticCast(p, Object), OBJPFM) != p ||
        p->PDB_PROP_PFM_SUPPORTS_ACPI || p->PDB_PROP_PFM_POSSIBLE_HIGHRES_BOOT)
        return 0;
    const NBSI_OBJ *n = &p->nbsi;
    if (n->curMaxNbsiOSes != 1 || n->DriverVer.OS || n->DriverVer.DX ||
        n->DriverVer.Rev || n->nbsiBlankPathHash)
        return 0;
    for (NvU32 i = 0; i < MAX_NBSI_OS; ++i)
        if (n->nbsiOSstr[i][0] || n->nbsiOSstrLen[i] ||
            n->nbsiOSstrHash[i] != FNV1_32_INIT)
            return 0;
    for (NvU32 i = 0; i < NV_MAX_DEVICES; ++i)
        if (n->availDirLoc[i] != NBSI_TBL_SOURCE_ALL ||
            n->pTblCache[i] || n->nbsiDrvrTable[i] || n->regOverrideList[i])
            return 0;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(p->acpiIdMapping); ++i)
        for (NvU32 j = 0; j < NV_ARRAY_ELEMENTS(p->acpiIdMapping[i]); ++j)
            if (p->acpiIdMapping[i][j].acpiId || p->acpiIdMapping[i][j].displayId ||
                p->acpiIdMapping[i][j].dodIndex)
                return 0;
    Object *base = staticCast(p, Object);
    return objGetDirectParent(base) == fixture_parent &&
           !objGetChild(base) && !objGetSibling(base) && !objEventBus(base);
}

static int carve_identity(CarveoutMgr *p, int live)
{
    if (!p || objGetClassId(p) != classId(CarveoutMgr) ||
        objGetClassInfo(p) != classInfo(CarveoutMgr) ||
        dynamicCast(staticCast(p, Object), CarveoutMgr) != p ||
        p->pHeap || p->base || p->size || p->attachedGpuMask ||
        (!!p->pStateLock != !!live))
        return 0;
    Object *base = staticCast(p, Object);
    return objGetDirectParent(base) == fixture_parent &&
           !objGetChild(base) && !objEventBus(base) && fixture_pfm &&
           objGetSibling(base) == staticCast(fixture_pfm, Object) &&
           objGetChild(fixture_parent) == base;
}

static int tree_shape(void)
{
    if (!parent_identity())
        return 0;
    if (fixture_pfm && !pfm_defaults())
        return 0;
    if (fixture_carve)
        return carve_identity(fixture_carve, 1);
    return objGetChild(fixture_parent) ==
           (fixture_pfm ? staticCast(fixture_pfm, Object) : NULL);
}

static int fault_admitted(NvU32 site)
{
    NvU64 owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    return owner && owner == neko_nv_thread() && !neko_nv_in_irq() &&
           neko_nv_init_fixture_allowed() && site == fault_site &&
           !fault_hits && fixture_parent && parent_identity();
}

int neko_nv_sys_child_alloc_fault(const void *parent, uint32_t site)
{
    if ((site != NEKO_NV_SYSC_PFM_OBJECT && site != NEKO_NV_SYSC_CARVE_OBJECT) ||
        !fault_admitted(site) || parent != staticCast(fixture_parent, Dynamic) ||
        !tree_shape() || fixture_carve ||
        (!!fixture_pfm != (site == NEKO_NV_SYSC_CARVE_OBJECT)))
        return 0;
    ++fault_hits;
    return 1;
}

int neko_nv_sys_child_mutex_fault(const void *child)
{
    // Only the actual generated newly linked CarveoutMgr is admitted. The
    // normal raw vendor path never reads child fields through this fixture
    // unless its exact thread and one-shot site have already matched.
    if (!fault_admitted(NEKO_NV_SYSC_CARVE_MUTEX) || !fixture_pfm ||
        fixture_carve || !pfm_defaults() ||
        !carve_identity((CarveoutMgr *)child, 0))
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site)
{
    if (__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) || !parent_ready() ||
        !tree_shape())
        return 0;
    NvU64 thread = neko_nv_thread();
    if (!thread)
        return 0;
    fault_site = site;
    fault_hits = 0;
    __atomic_store_n(&fault_thread, thread, __ATOMIC_RELEASE);
    return 1;
}

static int disarm_fault(void)
{
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    int hit = fault_hits == 1;
    fault_site = fault_hits = 0;
    return hit;
}

typedef PORT_MEM_TRACK_ALLOCATOR_STATS Stats;
static int active_snapshot(Stats *out)
{
    return portMemExTrackingGetActiveStats(NULL, out) == NV_OK;
}
static int total_snapshot(Stats *out)
{
    return portMemExTrackingGetTotalStats(NULL, out) == NV_OK;
}
static int equal_stats(const Stats *a, const Stats *b)
{
    return a->numAllocations == b->numAllocations &&
           a->allocatedSize == b->allocatedSize &&
           a->usefulSize == b->usefulSize && a->metaSize == b->metaSize;
}
static int same_active(const Stats *expected)
{
    Stats now;
    return active_snapshot(&now) && equal_stats(&now, expected);
}
static int same_total(const Stats *expected)
{
    Stats now;
    return total_snapshot(&now) && equal_stats(&now, expected);
}

static int active_count(const Stats *before, NvU32 n)
{
    if (!n)
        return same_active(before);
    Stats live;
    if (!active_snapshot(&live) || live.numAllocations < before->numAllocations ||
        live.numAllocations - before->numAllocations != n)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live.usefulSize > before->usefulSize && live.allocatedSize > before->allocatedSize;
#else
    return !before->usefulSize && !live.usefulSize &&
           before->metaSize == (NvLength)before->numAllocations * PORT_MEM_STAGING_SIZE &&
           live.metaSize == (NvLength)live.numAllocations * PORT_MEM_STAGING_SIZE &&
           before->allocatedSize == before->metaSize && live.allocatedSize == live.metaSize;
#endif
}

static int total_count(const Stats *before, const Stats *after, NvU32 n)
{
    const NvLength requests[] = {
        sizeof(Object), sizeof(OBJPFM), sizeof(CarveoutMgr), portSyncMutexSize,
    };
    NvLength bytes = 0;
    if (n > NV_ARRAY_ELEMENTS(requests))
        return 0;
    if (!n)
        return equal_stats(before, after);
    for (NvU32 i = 0; i < n; ++i) {
        if (!requests[i] || requests[i] > ~(NvLength)0 - bytes)
            return 0;
        bytes += requests[i];
    }
    return after->numAllocations >= before->numAllocations &&
           after->numAllocations - before->numAllocations == n &&
           after->usefulSize >= before->usefulSize &&
           after->usefulSize - before->usefulSize >= bytes &&
           after->allocatedSize > before->allocatedSize;
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] private NVOC child fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int retire_tree(void)
{
    if (!tree_shape() || __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    if (fixture_carve) {
        // Only this verified empty manager, never a heap/attachment owner.
        objDelete(fixture_carve);
        fixture_carve = NULL;
        if (!tree_shape())
            return 0;
    }
    if (fixture_pfm) {
        objDelete(fixture_pfm);
        fixture_pfm = NULL;
        if (!tree_shape())
            return 0;
    }
    objDelete(fixture_parent);
    fixture_parent = NULL;
    return tree_empty();
}

static int cycle(NvU32 fault, const Stats *baseline)
{
    Stats before, after;
    if (!tree_empty() || !same_active(baseline) || !total_snapshot(&before) ||
        !parent_ready())
        return fail_stage("initial cold actual tree");
    NV_STATUS status = objCreate(&fixture_parent, NVOC_NULL_OBJECT, Object);
    if (status != NV_OK)
        return fail_stage("actual private parent allocation");
    if (!tree_shape())
        return fail_stage("actual empty parent identity");
    int ok = active_count(baseline, 1);
    if (!ok) {
        (void)retire_tree();
        return fail_stage("parent active allocation");
    }

    Dynamic *child = NULL;
    int inject = fault == NEKO_NV_SYSC_PFM_OBJECT;
    if (inject && !arm_fault(fault)) {
        (void)retire_tree();
        return fail_stage("PFM fault arm");
    }
    status = objCreateDynamic(&child, fixture_parent, classInfo(OBJPFM));
    int hit = inject ? disarm_fault() : 0;
    if (status == NV_OK) {
        fixture_pfm = dynamicCast(child, OBJPFM);
        if (!fixture_pfm || !tree_shape())
            return fail_stage("actual PFM generated constructor ownership");
    } else if (child || !tree_shape()) {
        // An unknown partially published child is not ours to retire.
        return fail_stage("PFM constructor unexpectedly retained child");
    }
    NvU32 completed = fixture_pfm ? 2 : 1;
    ok = active_count(baseline, completed) &&
         total_snapshot(&after) && total_count(&before, &after, completed);
    if (inject || status != NV_OK) {
        ok &= inject && status == NV_ERR_NO_MEMORY && hit && !fixture_pfm;
        goto finish;
    }
    if (!ok)
        goto finish;

    child = NULL;
    inject = fault == NEKO_NV_SYSC_CARVE_OBJECT || fault == NEKO_NV_SYSC_CARVE_MUTEX;
    if (inject && !arm_fault(fault)) {
        ok = 0;
        goto finish;
    }
    status = objCreateDynamic(&child, fixture_parent, classInfo(CarveoutMgr));
    hit = inject ? disarm_fault() : 0;
    if (status == NV_OK) {
        fixture_carve = dynamicCast(child, CarveoutMgr);
        if (!fixture_carve || !tree_shape())
            return fail_stage("actual empty CarveoutMgr generated ownership");
    } else if (child || !tree_shape()) {
        // Ensure generated failure removed only its newly linked child;
        // exact original OBJPFM identity/defaults must still be retained.
        return fail_stage("CarveoutMgr rollback retained unexpected child");
    }
    completed = fixture_carve ? 4 : 2;
    ok = total_snapshot(&after);
    if (!ok) {
        (void)retire_tree();
        return fail_stage("CarveoutMgr cumulative snapshot");
    }
    ok = active_count(baseline, completed);
    if (inject) {
        NV_STATUS expected = fault == NEKO_NV_SYSC_CARVE_MUTEX ?
                             NV_ERR_INSUFFICIENT_RESOURCES : NV_ERR_NO_MEMORY;
        NvU32 expected_completed = fault == NEKO_NV_SYSC_CARVE_MUTEX ? 3 : 2;
        ok &= status == expected && hit && !fixture_carve &&
              total_count(&before, &after, expected_completed);
    } else {
        ok &= status == NV_OK && fixture_carve &&
              total_count(&before, &after, 4);
    }
finish:
    if (!total_snapshot(&after) || !retire_tree() ||
        !same_active(baseline) || !same_total(&after))
        return fail_stage("actual reverse destruction/cold counters");
    if (!ok) {
        neko_nv_log("[nvidia] private NVOC child fixture site/status/hit ");
        neko_nv_log_number(fault);
        neko_nv_log("/");
        neko_nv_log_number(status);
        neko_nv_log("/");
        neko_nv_log_number(hit != 0);
        neko_nv_log("\n");
    }
    return ok;
}

int neko_nv_sys_child_boot_check(void)
{
    if (!parent_ready() || !neko_nv_sys_child_boot_clean() || !neko_nv_early_assertions_clear())
        return fail_stage("initial private prerequisites");
    Stats baseline;
    if (!active_snapshot(&baseline))
        return fail_stage("outer actual active baseline");
    fixture_unverified = NV_TRUE;
    int ok = cycle(0, &baseline);
    for (NvU32 site = NEKO_NV_SYSC_PFM_OBJECT; ok && site <= NEKO_NV_SYSC_CARVE_MUTEX; ++site)
        ok = cycle(site, &baseline) && cycle(0, &baseline);
    if (!tree_empty() || !same_active(&baseline) || !parent_ready())
        return fail_stage("final actual cold tree/parent state");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("child cycle or early assertion");
    neko_nv_log("[nvidia] actual pinned private NVOC OBJPFM and empty CarveoutMgr child ownership, three allocation refusal rollbacks and cold restart passed; no OBJSYS, discovery or heap\n");
    return 1;
}
