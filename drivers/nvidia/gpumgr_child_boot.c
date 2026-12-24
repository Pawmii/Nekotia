// Private actual NVOC Object parent, independent Object sibling and original
// empty OBJGPUMGR. No GPU, registration, SYS, architecture child or cache
// entry. Only the generated object's allocation is fault-injected; the
// pinned native GPU manager constructor assertions are not altered.
#include "core/core.h"
#include "core/system.h"
#include "nvoc/object.h"
#include "gpu_mgr/gpu_mgr.h"
#include "ctrl/ctrlc56f.h"
#include "gpumgr_child_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native GPU manager fixture requires real active and cumulative NVPort tracking"
#endif

static Object *fixture_parent;
static Object *fixture_sibling;
static OBJGPUMGR *fixture_manager;
static NvU64 fault_thread;
static NvU32 fault_hits;
static NvBool fixture_unverified;

static int parent_ready(void)
{
    return neko_nv_init_fixture_allowed() && neko_nv_can_sleep() &&
           neko_nv_port_base_check() && neko_nv_log_sink_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
           neko_nv_registry_boot_clean() && neko_nv_tls_native_idle() &&
           neko_nv_thread_native_idle() && !SYS_GET_INSTANCE();
}

static int actual_cold(void)
{
    return !fixture_parent && !fixture_sibling && !fixture_manager &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) && !fault_hits;
}

int neko_nv_gpumgr_child_boot_clean(void)
{
    return !fixture_unverified && actual_cold();
}

static int plain_object(const Object *p)
{
    return p && objGetClassInfo((Object *)p) == classInfo(Object) &&
           objGetClassId((Object *)p) == classId(Object);
}

static int parent_identity(void)
{
    return plain_object(fixture_parent) &&
           !objGetDirectParent(fixture_parent) && !objGetSibling(fixture_parent) &&
           !objEventBus(fixture_parent);
}

static int sibling_identity(void)
{
    return plain_object(fixture_sibling) &&
           objGetDirectParent(fixture_sibling) == fixture_parent &&
           !objGetSibling(fixture_sibling) && !objGetChild(fixture_sibling) &&
           !objEventBus(fixture_sibling);
}

static int uniform_bytes(const void *memory, NvLength size, NvU8 value)
{
    const NvU8 *bytes = memory;
    for (NvLength i = 0; i < size; ++i)
        if (bytes[i] != value) return 0;
    return 1;
}

static int manager_storage(void)
{
    OBJGPUMGR *p = fixture_manager;
    if (!p || objGetClassInfo(p) != classInfo(OBJGPUMGR) ||
        objGetClassId(p) != classId(OBJGPUMGR) ||
        dynamicCast(staticCast(p, Object), OBJGPUMGR) != p)
        return 0;
    Object *base = staticCast(p, Object);
    if (objGetDirectParent(base) != fixture_parent || objGetChild(base) ||
        objEventBus(base) || objGetSibling(base) != fixture_sibling ||
        objGetChild(fixture_parent) != base)
        return 0;

    // These are the four genuine native allocated lock wrappers, not
    // device/API lock acquisition or a permission to use the manager.
    const void *locks[] = {p->pChildListMutex, p->probedGpusLock,
                          p->pcieP2PCapsInfoLock, p->cachedMIGInfoLock};
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(locks); ++i) {
        if (!locks[i]) return 0;
        for (NvU32 j = 0; j < i; ++j)
            if (locks[j] == locks[i]) return 0;
    }

    // Genuine constructor sentinels/zero storage only. Never insert or
    // look up a GPU, call a cache API or create an architecture child.
    if (p->numGpuHandles || p->gpuAttachCount || p->gpuAttachMask ||
        p->gpuMonolithicRmMask || p->persistentSwStateGpuMask ||
        p->deviceCount || p->powerDisconnectedGpuCount ||
        p->pcieP2PCapsInfoCache.real.base.pHead ||
        p->pcieP2PCapsInfoCache.real.base.pTail ||
        p->pcieP2PCapsInfoCache.real.base.count ||
        !uniform_bytes(p->cachedMIGInfo, sizeof(p->cachedMIGInfo), 0) ||
        !uniform_bytes(p->currentGpuInstances, sizeof(p->currentGpuInstances), 0xff) ||
        p->ccAttackerAdvantage != SECURITY_POLICY_ATTACKER_ADVANTAGE_DEFAULT)
        return 0;

    PROBEDGPU expected;
    portMemSet(&expected, 0, sizeof(expected));
    expected.gpuId = NV0000_CTRL_GPU_INVALID_ID;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(p->probedGpus); ++i)
        if (portMemCmp(&p->probedGpus[i], &expected, sizeof(expected)) != 0)
            return 0;
    GPU_HANDLE_ID handle;
    portMemSet(&handle, 0, sizeof(handle));
    handle.gpuInstance = NV_MAX_DEVICES;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(p->gpuHandleIDList); ++i)
        if (portMemCmp(&p->gpuHandleIDList[i], &handle, sizeof(handle)) != 0)
            return 0;
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(p->pGpuGrpTable); ++i)
        if (p->pGpuGrpTable[i]) return 0;
    return 1;
}

static int tree_shape(void)
{
    if (!parent_identity() || (fixture_sibling && !sibling_identity()))
        return 0;
    if (fixture_manager)
        return fixture_sibling && manager_storage();
    return objGetChild(fixture_parent) == fixture_sibling;
}

int neko_nv_gpumgr_child_alloc_fault(const void *parent)
{
    const NvU64 owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!owner || owner != neko_nv_thread() || neko_nv_in_irq() ||
        !neko_nv_init_fixture_allowed() || fault_hits || !fixture_parent ||
        parent != staticCast(fixture_parent, Dynamic) || !fixture_sibling ||
        fixture_manager || !tree_shape())
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(void)
{
    NvU64 owner = neko_nv_thread();
    if (!owner || __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) ||
        !parent_ready() || !fixture_sibling || fixture_manager || !tree_shape())
        return 0;
    fault_hits = 0;
    __atomic_store_n(&fault_thread, owner, __ATOMIC_RELEASE);
    return 1;
}

static int disarm_fault(void)
{
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    const int hit = fault_hits == 1;
    fault_hits = 0;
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
           a->usefulSize == b->usefulSize && a->allocatedSize == b->allocatedSize &&
           a->metaSize == b->metaSize;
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
    if (!n) return same_active(before);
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
    // Parent, independent sibling, manager, actual child/probed/P2P
    // mutexes and actual MIG-info RW lock; no GPU or cache allocations.
    const NvLength requests[] = {
        sizeof(Object), sizeof(Object), sizeof(OBJGPUMGR),
        portSyncMutexSize, portSyncMutexSize, portSyncMutexSize, portSyncRwLockSize
    };
    NvLength bytes = 0;
    if (n > NV_ARRAY_ELEMENTS(requests)) return 0;
    if (!n) return equal_stats(before, after);
    for (NvU32 i = 0; i < n; ++i) {
        if (!requests[i] || requests[i] > ~(NvLength)0 - bytes) return 0;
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
    neko_nv_log("[nvidia] private NVOC GPU manager fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int retire_tree(void)
{
    // Only this exact empty tree and actual unused manager are retired.
    // The original full destructor traverses children/cleans real P2P
    // storage; the fixture never supplies a GPU/cache record.
    if (!parent_ready() || !tree_shape() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    if (fixture_manager) {
        objDelete(fixture_manager);
        fixture_manager = NULL;
        if (!tree_shape()) return 0;
    }
    if (fixture_sibling) {
        objDelete(fixture_sibling);
        fixture_sibling = NULL;
        if (!tree_shape()) return 0;
    }
    objDelete(fixture_parent);
    fixture_parent = NULL;
    return actual_cold();
}

static int cycle(int inject, const Stats *baseline)
{
    Stats before, after;
    if (!actual_cold() || !same_active(baseline) || !total_snapshot(&before) || !parent_ready())
        return fail_stage("initial cold actual tree");
    if (objCreate(&fixture_parent, NVOC_NULL_OBJECT, Object) != NV_OK)
        return fail_stage("actual Object parent allocation");
    if (!tree_shape())
        return fail_stage("actual parent identity");
    if (!active_count(baseline, 1)) {
        (void)retire_tree();
        return fail_stage("parent active allocation evidence");
    }
    if (objCreate(&fixture_sibling, fixture_parent, Object) != NV_OK) {
        if (tree_shape()) (void)retire_tree();
        return fail_stage("actual independent Object sibling allocation");
    }
    if (!tree_shape())
        return fail_stage("actual independent sibling identity");
    if (!active_count(baseline, 2) || !total_snapshot(&after) ||
        !total_count(&before, &after, 2)) {
        (void)retire_tree();
        return fail_stage("parent/sibling active/cumulative evidence");
    }

    Dynamic *child = NULL;
    if (inject && !arm_fault()) {
        (void)retire_tree();
        return fail_stage("private generated allocation fault admission");
    }
    NV_STATUS status = objCreateDynamic(&child, fixture_parent, classInfo(OBJGPUMGR));
    const int hit = inject ? disarm_fault() : 0;
    if (status == NV_OK) {
        fixture_manager = dynamicCast(child, OBJGPUMGR);
        if (!fixture_manager || !tree_shape())
            return fail_stage("actual empty GPU manager identity/storage");
    } else if (child || !tree_shape()) {
        // The actual generated rollback must preserve the independent
        // sibling and not leave a partial object behind.
        return fail_stage("generated GPU manager failure retained unknown child");
    }

    int measured = total_snapshot(&after);
    int ok = measured && (inject ?
        status == NV_ERR_NO_MEMORY && hit && !fixture_manager &&
            active_count(baseline, 2) && total_count(&before, &after, 2) :
        status == NV_OK && fixture_manager && active_count(baseline, 7) &&
            total_count(&before, &after, 7));

    if (!retire_tree() || !same_active(baseline) ||
        (measured && !same_total(&after)))
        return fail_stage("actual reverse destruction/cold counters");
    if (!ok) {
        neko_nv_log("[nvidia] private NVOC GPU manager fixture injection/status/hit ");
        neko_nv_log_number(inject != 0);
        neko_nv_log("/");
        neko_nv_log_number(status);
        neko_nv_log("/");
        neko_nv_log_number(hit != 0);
        neko_nv_log("\n");
    }
    return ok;
}

int neko_nv_gpumgr_child_boot_check(void)
{
    if (!parent_ready() || !neko_nv_gpumgr_child_boot_clean() ||
        !neko_nv_early_assertions_clear())
        return fail_stage("initial root-only prerequisites");
    Stats baseline;
    if (!active_snapshot(&baseline))
        return fail_stage("outer actual active baseline");
    fixture_unverified = NV_TRUE;
    int ok = cycle(0, &baseline) && cycle(1, &baseline) && cycle(0, &baseline);
    if (!actual_cold() || !same_active(&baseline) || !parent_ready())
        return fail_stage("final actual cold tree/parent prerequisites");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or early assertion");
    // Original native lock allocation assertions remain untouched. Only
    // the actual generated object allocation refusal is exercised here.
    neko_nv_log("[nvidia] actual pinned private NVOC empty OBJGPUMGR storage, generated allocation refusal and cold restart passed; no GPU entries or OBJSYS\n");
    return 1;
}
