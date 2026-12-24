// Actual resource-server storage construction on a private, never-published
// RsServer. No global RM server, class catalogue, client lookup, resource
// control or permission operation is executed.
#include "core/core.h"
#include "core/system.h"
#include "resserv/resserv.h"
#include "resserv/rs_server.h"
#include "server_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native empty server fixture requires actual NvPort active and cumulative allocation tracking"
#endif

// Keep the exact storage in the module even on uncertain ownership; never
// return dangling stack-owned state or adopt the actual global g_resServ.
static RsServer fixture_server;
static NvU64 fixture_thread;
static NvU32 armed_site, fault_hits;
static NvBool fixture_unverified;

int neko_nv_server_fixture_owns(const void *server)
{
    NvU64 owner = __atomic_load_n(&fixture_thread, __ATOMIC_ACQUIRE);
    return server == &fixture_server && owner && owner == neko_nv_thread() &&
           !neko_nv_in_irq() && neko_nv_init_fixture_allowed();
}

int neko_nv_server_alloc_fault(const void *server, uint32_t site)
{
    // Normal resource-server construction (including g_resServ) never
    // consumes a private local object's one-shot allocation refusal.
    if (!neko_nv_server_fixture_owns(server) ||
        __atomic_load_n(&armed_site, __ATOMIC_ACQUIRE) != site || fault_hits)
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site)
{
    if (!neko_nv_server_fixture_owns(&fixture_server) ||
        !neko_nv_server_storage_cold(&fixture_server) ||
        __atomic_load_n(&armed_site, __ATOMIC_ACQUIRE))
        return 0;
    fault_hits = 0;
    __atomic_store_n(&armed_site, site, __ATOMIC_RELEASE);
    return 1;
}

static int disarm_fault(void)
{
    __atomic_store_n(&armed_site, 0, __ATOMIC_RELEASE);
    int hit = fault_hits == 1;
    fault_hits = 0;
    return hit;
}

int neko_nv_server_boot_clean(void)
{
    return !fixture_unverified &&
           !__atomic_load_n(&fixture_thread, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&armed_site, __ATOMIC_ACQUIRE) &&
           neko_nv_server_storage_cold(&fixture_server);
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

static int cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, NvBool caller_copy)
{
    return neko_nv_server_storage_cold(&fixture_server) &&
           fixture_server.bUnlockedParamCopy == caller_copy &&
           !fixture_server.bRouteToPhysicalLockBypass &&
           same_allocations(baseline);
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] private empty resource-server fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

// Compare the actual vendor-generated private list records only. These
// metadata checks never invoke sharing or access evaluation for a client.
static int policy_matches(const RS_SHARE_POLICY *actual, NvU16 type, NvU8 action)
{
    RS_SHARE_POLICY expected;
    portMemSet(&expected, 0, sizeof(expected));
    expected.type = type;
    expected.action = action;
    RS_ACCESS_MASK_ADD(&expected.accessMask, RS_ACCESS_DUP_OBJECT);
    return actual && portMemCmp(actual, &expected, sizeof(expected)) == 0;
}

static int actual_policies(void)
{
    RsShareList *defaults = &fixture_server.defaultInheritedSharePolicyList;
    RsShareList *internal = &fixture_server.globalInternalSharePolicyList;
    if (listCount(defaults) != 1 || listCount(internal) != 2)
        return 0;
    RS_SHARE_POLICY *pid = listHead(defaults);
    RS_SHARE_POLICY *first = listHead(internal);
    RS_SHARE_POLICY *second = first ? listNext(internal, first) : NULL;
    return policy_matches(pid, RS_SHARE_TYPE_PID, 0) &&
           policy_matches(first, RS_SHARE_TYPE_SMC_PARTITION, RS_SHARE_ACTION_FLAG_REQUIRE) &&
           policy_matches(second, RS_SHARE_TYPE_FM_CLIENT, 0);
}

static int actual_unused_storage(NvBool caller_copy)
{
    return neko_nv_server_storage_empty(&fixture_server) &&
           fixture_server.privilegeLevel == RS_PRIV_LEVEL_HOST &&
           fixture_server.bRsAccessEnabled &&
           fixture_server.bUnlockedParamCopy == caller_copy &&
           !fixture_server.bRouteToPhysicalLockBypass &&
           !fixture_server.bPerClientLockDisabled && !fixture_server.pGlobalClientLock &&
           fixture_server.clientHandleBase == RS_CLIENT_HANDLE_BASE &&
           fixture_server.internalHandleBase == RS_CLIENT_INTERNAL_HANDLE_BASE &&
           !fixture_server.clientCurrentHandleIndex && !fixture_server.roTopLockApiMask &&
           actual_policies();
}

// Allocation sequence in the exact pinned native profile. The local
// server allocator itself is one global wrapper, followed by an actual
// bucket array, three actual spin wrappers and three actual list nodes.
// The disabled-list lock is the final allocation, after all policy nodes.
static NvLength requested_for_completed(NvU32 completed)
{
    const NvLength node = sizeof(ListNode) + sizeof(RS_SHARE_POLICY);
    const NvLength requests[] = {
        PORT_MEM_ALLOCATOR_SIZE, sizeof(RsClientList) * RS_CLIENT_HANDLE_BUCKET_COUNT,
        portSyncSpinlockSize, portSyncSpinlockSize, node, node, node, portSyncSpinlockSize
    };
    NvLength total = 0;
    if (completed > NV_ARRAY_ELEMENTS(requests) || !portSyncSpinlockSize)
        return 0;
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
        live->numAllocations - before->numAllocations != NEKO_NV_SERVER_DISABLED_LOCK)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live->usefulSize > before->usefulSize && live->allocatedSize > before->allocatedSize;
#else
    // Actual native release uses count-only active tracking.
    return !before->usefulSize && !live->usefulSize &&
           before->metaSize == (NvLength)before->numAllocations * PORT_MEM_STAGING_SIZE &&
           live->metaSize == (NvLength)live->numAllocations * PORT_MEM_STAGING_SIZE &&
           before->allocatedSize == before->metaSize && live->allocatedSize == live->metaSize;
#endif
}

static int actual_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, NvBool caller_copy)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_live, live, owned;
    if (!cold(baseline, caller_copy) || !total_snapshot(&total_before))
        return fail_stage("cold/cumulative baseline");
    NV_STATUS status = serverConstruct(&fixture_server, RS_PRIV_LEVEL_HOST, 0);
    if (status != NV_OK) {
        neko_nv_log("[nvidia] private empty resource-server constructor status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    if (!neko_nv_server_storage_empty(&fixture_server))
        return fail_stage("actual unused storage ownership");
    // The global tracker includes the allocator wrapper; its private
    // allocator tracks its own seven actual suballocations.
    int ok = actual_unused_storage(caller_copy) &&
             allocation_snapshot(&live) && total_snapshot(&total_live) &&
             actual_active_delta(baseline, &live) &&
             actual_total_delta(&total_before, &total_live, NEKO_NV_SERVER_DISABLED_LOCK) &&
             portMemExTrackingGetActiveStats(fixture_server.pAllocator, &owned) == NV_OK &&
             owned.numAllocations == NEKO_NV_SERVER_DISABLED_LOCK - 1;
    if (!ok) fail_stage("actual policies/storage or active/cumulative allocation evidence");
    if (ok) {
        ok = serverConstruct(&fixture_server, RS_PRIV_LEVEL_HOST, 0) == NV_ERR_STATE_IN_USE &&
             actual_unused_storage(caller_copy) && same_allocations(&live) &&
             same_total(&total_live);
        if (!ok) fail_stage("duplicate constructor changed owner/counters");
    }
    if (neko_nv_server_fixture_destroy(&fixture_server) != NV_OK ||
        !cold(baseline, caller_copy))
        return fail_stage("actual empty destructor did not restore baseline");
    if (neko_nv_server_fixture_destroy(&fixture_server) != NV_ERR_INVALID_OBJECT ||
        !cold(baseline, caller_copy) || (ok && !same_total(&total_live)))
        return fail_stage("duplicate destructor changed baseline");
    return ok;
}

static int failure_cycle(NvU32 site, const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                         NvBool caller_copy)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_after;
    if (!cold(baseline, caller_copy) || !total_snapshot(&total_before) || !arm_fault(site))
        return fail_stage("exact fault admission/baseline");
    NV_STATUS status = serverConstruct(&fixture_server, RS_PRIV_LEVEL_HOST, 0);
    int hit = disarm_fault();
    int is_cold = cold(baseline, caller_copy);
    int totals_ok = total_snapshot(&total_after) &&
                    actual_total_delta(&total_before, &total_after, site - 1);
    // Each real allocation completed before the exact fault is proven by
    // the cumulative counters, and every active allocation must retire.
    if (status != NV_ERR_INSUFFICIENT_RESOURCES || !hit || !is_cold || !totals_ok) {
        neko_nv_log("[nvidia] private empty resource-server fault site/status/hit/cold/cumulative ");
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
        return 0;
    }
    if (neko_nv_server_fixture_destroy(&fixture_server) != NV_ERR_INVALID_OBJECT ||
        !cold(baseline, caller_copy) || !same_total(&total_after))
        return fail_stage("cold destruction after exact fault");
    return actual_cycle(baseline, caller_copy);
}

int neko_nv_server_boot_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_early_assertions_clear() || !neko_nv_server_boot_clean() ||
        !neko_nv_port_base_check() || !neko_nv_log_sink_check() ||
        !neko_nv_log_vendor_absent() || !neko_nv_control_events_absent() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !neko_nv_registry_boot_clean() || SYS_GET_INSTANCE())
        return fail_stage("private root-only prerequisites");
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    NvU64 thread = neko_nv_thread();
    if (!thread || !allocation_snapshot(&baseline))
        return fail_stage("outer allocation baseline");
    fixture_unverified = NV_TRUE;
    __atomic_store_n(&fixture_thread, thread, __ATOMIC_RELEASE);

    // The caller-owned copy-policy field must survive both failures and
    // real lifetimes. Neither setting is applied to any real resource.
    fixture_server.bUnlockedParamCopy = NV_TRUE;
    int ok = actual_cycle(&baseline, NV_TRUE);
    for (NvU32 site = NEKO_NV_SERVER_ALLOCATOR; ok && site <= NEKO_NV_SERVER_DISABLED_LOCK; ++site)
        ok = failure_cycle(site, &baseline, NV_TRUE);
    if (ok) {
        fixture_server.bUnlockedParamCopy = NV_FALSE;
        ok = actual_cycle(&baseline, NV_FALSE);
    }

    // Only a verified unused actual owner may be retired on failure.
    if (!neko_nv_server_storage_cold(&fixture_server) &&
        (!neko_nv_server_storage_empty(&fixture_server) ||
         neko_nv_server_fixture_destroy(&fixture_server) != NV_OK))
        return fail_stage("uncertain actual owner retained");
    if (!neko_nv_server_storage_cold(&fixture_server) ||
        !same_allocations(&baseline) ||
        __atomic_load_n(&armed_site, __ATOMIC_ACQUIRE))
        return fail_stage("final actual cold/baseline");
    // Retain the fixture receipt until every actual private prerequisite
    // and absent upstream owner is verified, not just the local storage.
    if (!neko_nv_init_fixture_allowed() || !neko_nv_port_base_check() ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_control_events_absent() || !neko_nv_registry_boot_clean() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        SYS_GET_INSTANCE())
        return fail_stage("final actual private parent/absence");
    fixture_server.bUnlockedParamCopy = NV_FALSE;
    __atomic_store_n(&fixture_thread, 0, __ATOMIC_RELEASE);
    fixture_unverified = NV_FALSE;
    // A diagnostic/assertion failure with proven clean ownership remains
    // an ordinary failed fixture, not a reason to retire unknown owners.
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or early assertion");
    neko_nv_log("[nvidia] actual pinned private empty resource-server storage, eight allocation refusal rollbacks and cold restart passed; no global server, clients or catalogue\n");
    return 1;
}
