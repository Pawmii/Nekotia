// Real private NVOC Object, independent sibling, and actual empty Fabric
// child storage only. No SYS, GPU, peer/fabric/NVLink operation, resource,
// event or capability grant. The actual class, policy and destructor
// assertions stay vendor; only exact private allocation refusals are armed.
#include "core/core.h"
#include "core/system.h"
#include "nvoc/object.h"
#include "compute/fabric.h"
#include "fabric_child_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native Fabric child fixture requires actual active and cumulative NVPort tracking"
#endif

static Object *fixture_parent, *fixture_sibling;
static Fabric *fixture_fabric;
static NvU64 fault_thread;
static NvU32 fault_site, fault_hits;
static NvBool fixture_unverified;

static int parent_ready(void)
{
    return neko_nv_init_fixture_allowed() && neko_nv_can_sleep() &&
           neko_nv_port_base_check() && neko_nv_log_sink_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
           neko_nv_registry_boot_clean() && neko_nv_tls_native_idle() &&
           neko_nv_thread_native_idle() && !SYS_GET_INSTANCE() &&
           neko_nv_port_native_refs() == 1;
}

static int actual_cold(void)
{
    return !fixture_parent && !fixture_sibling && !fixture_fabric &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           !fault_site && !fault_hits;
}

int neko_nv_fabric_child_boot_clean(void)
{
    return !fixture_unverified && actual_cold();
}

static int plain_object(Object *p)
{
    return p && objGetClassInfo(p) == classInfo(Object) &&
           objGetClassId(p) == classId(Object);
}

static int parent_identity(void)
{
    return plain_object(fixture_parent) && !objGetDirectParent(fixture_parent) &&
           !objGetSibling(fixture_parent) && !objEventBus(fixture_parent);
}

static int sibling_identity(void)
{
    return plain_object(fixture_sibling) &&
           objGetDirectParent(fixture_sibling) == fixture_parent &&
           !objGetSibling(fixture_sibling) && !objGetChild(fixture_sibling) &&
           !objEventBus(fixture_sibling);
}

static int fabric_identity(Fabric *p, NvU32 locks)
{
    if (!p || objGetClassInfo(p) != classInfo(Fabric) ||
        objGetClassId(p) != classId(Fabric) ||
        dynamicCast(staticCast(p, Object), Fabric) != p || !fixture_sibling)
        return 0;
    Object *base = staticCast(p, Object);
    return objGetDirectParent(base) == fixture_parent && !objGetChild(base) &&
           !objEventBus(base) && objGetSibling(base) == fixture_sibling &&
           objGetChild(fixture_parent) == base &&
           neko_nv_fabric_child_storage_is(p, locks);
}

static int tree_shape(void)
{
    if (!parent_identity() || (fixture_sibling && !sibling_identity()))
        return 0;
    if (fixture_fabric)
        return fixture_sibling && fabric_identity(fixture_fabric, 6);
    return objGetChild(fixture_parent) == fixture_sibling;
}

static int fault_allowed(NvU32 site)
{
    const NvU64 thread = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    return thread && thread == neko_nv_thread() &&
           !neko_nv_in_irq() && neko_nv_init_fixture_allowed() &&
           site == fault_site && !fault_hits && fixture_parent &&
           parent_identity() && fixture_sibling && sibling_identity() &&
           !fixture_fabric;
}

int neko_nv_fabric_child_object_fault(const void *parent)
{
    if (!fault_allowed(NEKO_NV_FABRIC_OBJECT) ||
        parent != staticCast(fixture_parent, Dynamic) || !tree_shape())
        return 0;
    ++fault_hits;
    return 1;
}

int neko_nv_fabric_child_lock_fault(const Fabric *child, uint32_t site)
{
    if (site < NEKO_NV_FABRIC_LIST_LOCK || site > NEKO_NV_FABRIC_MULTICAST_CACHE_LOCK ||
        !fault_allowed(site) ||
        !fabric_identity((Fabric *)child, site - NEKO_NV_FABRIC_LIST_LOCK))
        return 0;
    // Actual generated link and all preceding locks/container fields have
    // been verified in the matching vendor source. No ordinary caller's
    // pointer is inspected unless this exact private fault is admitted.
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site)
{
    NvU64 thread = neko_nv_thread();
    if (!thread || !parent_ready() || !tree_shape() || !fixture_sibling ||
        fixture_fabric || __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    fault_site = site;
    fault_hits = 0;
    __atomic_store_n(&fault_thread, thread, __ATOMIC_RELEASE);
    return 1;
}

static int disarm_fault(void)
{
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    const int hit = fault_hits == 1;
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
    // Original real Object parent/sibling, Fabric allocation and 6 locks.
    // Empty list/multimap initialization has no entry allocations.
    const NvLength requests[] = {
        sizeof(Object), sizeof(Object), sizeof(Fabric),
        portSyncRwLockSize, portSyncRwLockSize, portSyncRwLockSize,
        portSyncRwLockSize, portSyncRwLockSize, portSyncRwLockSize,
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
    neko_nv_log("[nvidia] private NVOC Fabric child fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int retire_tree(void)
{
    if (!parent_ready() || !tree_shape() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    if (fixture_fabric) {
        // Original actual destructor, all six locks and empty list/maps
        // verified. Never retire an unknown/attached/nonempty instance.
        objDelete(fixture_fabric);
        fixture_fabric = NULL;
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

static int cycle(NvU32 site, const Stats *baseline)
{
    Stats before, after;
    if (!actual_cold() || !same_active(baseline) || !total_snapshot(&before) || !parent_ready())
        return fail_stage("initial cold private tree");
    if (objCreate(&fixture_parent, NVOC_NULL_OBJECT, Object) != NV_OK)
        return fail_stage("actual Object parent allocation");
    if (!tree_shape())
        return fail_stage("actual parent identity");
    if (!active_count(baseline, 1)) {
        (void)retire_tree();
        return fail_stage("parent actual allocation evidence");
    }
    if (objCreate(&fixture_sibling, fixture_parent, Object) != NV_OK) {
        if (tree_shape()) (void)retire_tree();
        return fail_stage("actual independent sibling allocation");
    }
    if (!tree_shape())
        return fail_stage("actual sibling identity");
    if (!active_count(baseline, 2) || !total_snapshot(&after) ||
        !total_count(&before, &after, 2)) {
        (void)retire_tree();
        return fail_stage("parent/sibling actual allocation evidence");
    }
    Dynamic *child = NULL;
    if (site && !arm_fault(site)) {
        (void)retire_tree();
        return fail_stage("private allocation fault admission");
    }
    NV_STATUS status = objCreateDynamic(&child, fixture_parent, classInfo(Fabric));
    const int hit = site ? disarm_fault() : 0;
    if (status == NV_OK) {
        fixture_fabric = dynamicCast(child, Fabric);
        if (!fixture_fabric || !tree_shape())
            return fail_stage("actual Fabric generated ownership/empty storage");
    } else if (child || !tree_shape()) {
        // Original generated failure must unlink exactly the newly linked
        // child (if any) and leave the real sibling and parent alone.
        return fail_stage("generated Fabric failure retained unknown child");
    }

    int measured = total_snapshot(&after);
    // A generated object refusal owns no new allocation. A lock refusal
    // follows the actual child object and the earlier verified locks.
    NvU32 completed = site == NEKO_NV_FABRIC_OBJECT ? 2 : site + 1;
    int ok = measured && (site ?
        status == NV_ERR_NO_MEMORY && hit && !fixture_fabric &&
            active_count(baseline, 2) && total_count(&before, &after, completed) :
        status == NV_OK && fixture_fabric &&
            active_count(baseline, 9) && total_count(&before, &after, 9));
    if (!retire_tree() || !same_active(baseline) ||
        (measured && !same_total(&after)))
        return fail_stage("actual reverse destruction/cold counters");
    if (!ok) {
        neko_nv_log("[nvidia] private NVOC Fabric fixture site/status/hit ");
        neko_nv_log_number(site);
        neko_nv_log("/");
        neko_nv_log_number(status);
        neko_nv_log("/");
        neko_nv_log_number(hit != 0);
        neko_nv_log("\n");
    }
    return ok;
}

int neko_nv_fabric_child_boot_check(void)
{
    if (!parent_ready() || !neko_nv_fabric_child_boot_clean() || !neko_nv_early_assertions_clear())
        return fail_stage("initial root-only prerequisites");
    Stats baseline;
    if (!active_snapshot(&baseline))
        return fail_stage("outer actual active baseline");
    fixture_unverified = NV_TRUE;
    int ok = cycle(0, &baseline);
    for (NvU32 site = NEKO_NV_FABRIC_OBJECT; ok && site <= NEKO_NV_FABRIC_MULTICAST_CACHE_LOCK; ++site)
        ok = cycle(site, &baseline) && cycle(0, &baseline);
    if (!actual_cold() || !same_active(&baseline) || !parent_ready())
        return fail_stage("final actual cold tree and parent prerequisites");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or early assertion");
    neko_nv_log("[nvidia] actual pinned private NVOC empty Fabric storage, seven allocation refusal rollbacks and cold restart passed; no fabric operations, events or OBJSYS\n");
    return 1;
}
