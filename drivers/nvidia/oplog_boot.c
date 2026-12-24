// Actual pinned operational-event-log singleton lifecycle. The private
// root-only fixture creates no entries, events, bindings, scratch buffer,
// notification, real client or GPU work. All actual teardown remains vendor.
#include "core/core.h"
#include "core/system.h"
#include "diagnostics/op_event_log.h"
#include "oplog_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native operational-event-log fixture requires actual NvPort active and cumulative tracking"
#endif

// One actual prepublication owner, exact allocation site and thread only.
// The normal vendor singleton has no change to its idempotent contract.
static NvU64 fault_thread;
static NvU32 fault_site, fault_hits;
static NvBool fixture_unverified;

int neko_nv_oplog_alloc_fault(uint32_t site)
{
    NvU64 owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!owner || owner != neko_nv_thread() || neko_nv_in_irq() ||
        site != fault_site || fault_hits ||
        !neko_nv_init_fixture_allowed())
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site)
{
    if (__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) ||
        !neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_oplog_native_idle())
        return 0;
    NvU64 thread = neko_nv_thread();
    if (!thread) return 0;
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

int neko_nv_oplog_boot_clean(void)
{
    return !fixture_unverified &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           neko_nv_oplog_native_idle();
}

static int allocation_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetActiveStats(NULL, out) == NV_OK;
}

static int total_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetTotalStats(NULL, out) == NV_OK;
}

static int equal_stats(const PORT_MEM_TRACK_ALLOCATOR_STATS *a,
                       const PORT_MEM_TRACK_ALLOCATOR_STATS *b)
{
    return a->numAllocations == b->numAllocations &&
           a->allocatedSize == b->allocatedSize && a->usefulSize == b->usefulSize &&
           a->metaSize == b->metaSize;
}

static int same_allocations(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return allocation_snapshot(&now) && equal_stats(&now, before);
}

static int same_total(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return total_snapshot(&now) && equal_stats(&now, before);
}

static int cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return neko_nv_oplog_native_idle() && same_allocations(baseline);
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] operational-event-log empty fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int parent_ready(void)
{
    return neko_nv_init_fixture_allowed() && neko_nv_can_sleep() &&
           neko_nv_port_base_check() && neko_nv_log_sink_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
           neko_nv_registry_boot_clean() && neko_nv_tls_native_idle() &&
           neko_nv_thread_native_idle() && !SYS_GET_INSTANCE();
}

// Three actual vendor-tracked allocations in known native source order.
// Count-only release profile still tracks requested cumulative bytes.
static NvLength requested_for_completed(NvU32 completed)
{
    const NvLength requests[] = {
        neko_nv_oplog_native_object_size(), portSyncSpinlockSize, portSyncMutexSize
    };
    if (completed > NV_ARRAY_ELEMENTS(requests) ||
        !requests[0] || !requests[1] || !requests[2])
        return 0;
    NvLength total = 0;
    for (NvU32 i = 0; i < completed; ++i) {
        if (requests[i] > ~(NvLength)0 - total)
            return 0;
        total += requests[i];
    }
    return total;
}

static int actual_total_delta(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                              const PORT_MEM_TRACK_ALLOCATOR_STATS *after,
                              NvU32 completed)
{
    if (!completed) return equal_stats(before, after);
    NvLength bytes = requested_for_completed(completed);
    return bytes && after->numAllocations >= before->numAllocations &&
           after->numAllocations - before->numAllocations == completed &&
           after->usefulSize >= before->usefulSize &&
           after->usefulSize - before->usefulSize >= bytes &&
           after->allocatedSize > before->allocatedSize;
}

static int actual_active_delta(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                               const PORT_MEM_TRACK_ALLOCATOR_STATS *live)
{
    if (live->numAllocations < before->numAllocations ||
        live->numAllocations - before->numAllocations != NEKO_NV_OPLOG_MUTEX)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live->usefulSize > before->usefulSize && live->allocatedSize > before->allocatedSize;
#else
    return !before->usefulSize && !live->usefulSize &&
           before->metaSize == (NvLength)before->numAllocations * PORT_MEM_STAGING_SIZE &&
           live->metaSize == (NvLength)live->numAllocations * PORT_MEM_STAGING_SIZE &&
           before->allocatedSize == before->metaSize && live->allocatedSize == live->metaSize;
#endif
}

// This exact pointer is local to the admitted fixture; no pointer or
// ownership is returned to a caller. Never adopt a changed/live instance.
static int retire_empty(OpEventLog *owned)
{
    if (!owned || opEventLog != owned || !neko_nv_oplog_native_empty())
        return 0;
    opEventLogDestruct();
    return neko_nv_oplog_native_idle();
}

static int real_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_live, live;
    if (!cold(baseline) || !total_snapshot(&total_before) ||
        !requested_for_completed(NEKO_NV_OPLOG_MUTEX))
        return fail_stage("cold/cumulative baseline");
    NV_STATUS status = opEventLogConstruct();
    if (status != NV_OK) {
        neko_nv_log("[nvidia] operational-event-log fixture constructor status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    OpEventLog *owned = opEventLog;
    if (!owned || !neko_nv_oplog_native_empty())
        return fail_stage("actual unused singleton ownership");
    int ok = allocation_snapshot(&live) && total_snapshot(&total_live) &&
             actual_active_delta(baseline, &live) &&
             actual_total_delta(&total_before, &total_live, NEKO_NV_OPLOG_MUTEX);
    if (!ok) fail_stage("actual live active/cumulative allocation evidence");
    if (ok) {
        // Upstream duplicate construction is intentionally idempotent:
        // NV_OK with exactly the existing instance and no new allocation.
        ok = opEventLogConstruct() == NV_OK && opEventLog == owned &&
             neko_nv_oplog_native_empty() && same_allocations(&live) &&
             same_total(&total_live);
        if (!ok) fail_stage("duplicate constructor changed actual owner/counters");
    }
    // Original actual destructor drains empty lists under the real locks
    // and frees their allocations; never call it on an unknown instance.
    if (!retire_empty(owned) || !cold(baseline))
        return fail_stage("actual destructor did not restore active baseline");
    opEventLogDestruct();  // original cold duplicate is inert
    if (!cold(baseline) || (ok && !same_total(&total_live)))
        return fail_stage("duplicate destructor changed baseline");
    return ok;
}

static int failure_cycle(NvU32 site, const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_after;
    if (!cold(baseline) || !total_snapshot(&total_before) || !arm_fault(site))
        return fail_stage("exact fault admission/baseline");
    NV_STATUS status = opEventLogConstruct();
    int hit = disarm_fault();
    int is_cold = cold(baseline);
    int totals_ok = total_snapshot(&total_after) &&
                    actual_total_delta(&total_before, &total_after, site - 1);
    // Each earlier object/lock allocation actually occurred before its
    // exact refused successor and all active allocations were retired.
    if (status != NV_ERR_NO_MEMORY || !hit || !is_cold || !totals_ok) {
        neko_nv_log("[nvidia] operational-event-log fixture fault site/status/hit/cold/cumulative ");
        neko_nv_log_number(site);
        neko_nv_log("/");
        neko_nv_log_number(status);
        neko_nv_log("/");
        neko_nv_log_number(hit != 0);
        neko_nv_log("/");
        neko_nv_log_number(is_cold != 0);
        neko_nv_log("/");
        neko_nv_log_number(totals_ok != 0);
        neko_nv_log("\n");
        // An unexpected NV_OK from our own cold serialized constructor
        // may clean its verified unused instance, never a partial owner.
        if (status == NV_OK)
            (void)retire_empty(opEventLog);
        return 0;
    }
    opEventLogDestruct();
    if (!cold(baseline) || !same_total(&total_after))
        return fail_stage("cold duplicate destruction after exact fault");
    return real_cycle(baseline);
}

int neko_nv_oplog_boot_check(void)
{
    if (!parent_ready() || !neko_nv_early_assertions_clear() || !neko_nv_oplog_boot_clean())
        return fail_stage("initial root-only prerequisites");
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!allocation_snapshot(&baseline))
        return fail_stage("outer active allocation baseline");
    fixture_unverified = NV_TRUE;
    int ok = real_cycle(&baseline);
    for (NvU32 site = NEKO_NV_OPLOG_OBJECT; ok && site <= NEKO_NV_OPLOG_MUTEX; ++site)
        ok = failure_cycle(site, &baseline);

    // Do not release an unknown singleton or its actual supporting
    // owners. An assertion-only failure with proven cold state is normal.
    if (!cold(&baseline) || __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) ||
        !parent_ready())
        return fail_stage("final actual cold/parent prerequisites");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or early assertion");
    neko_nv_log("[nvidia] actual pinned empty operational-event-log singleton, three allocation refusal rollbacks and cold restart passed; no entries, bindings or notifications\n");
    return 1;
}
