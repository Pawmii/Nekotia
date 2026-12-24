// Real memory-export cache storage lifecycle, never a memory export.
// The original system.c wrapper and this private typed owner call the
// same exact derived constructor and inverse. No client or pData exists.
#include "core/core.h"
#include "core/system.h"
#include "sys_export_cache_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native system export-cache fixture requires actual active and cumulative allocation tracking"
#endif

static NvU64 fixture_thread;
static NvU32 fault_armed, fault_hits;
static NvBool fixture_unverified;

int neko_nv_sys_export_cache_fixture_allowed(void)
{
    const NvU64 owner = __atomic_load_n(&fixture_thread, __ATOMIC_ACQUIRE);
    return owner && owner == neko_nv_thread() && !neko_nv_in_irq() &&
           neko_nv_can_sleep() && neko_nv_init_fixture_allowed() && !SYS_GET_INSTANCE();
}

int neko_nv_sys_export_cache_alloc_fault(void)
{
    // The derivative additionally checks the exact private typed storage
    // tuple, so a normal system constructor cannot consume this refusal.
    if (!neko_nv_sys_export_cache_fixture_allowed() ||
        !__atomic_load_n(&fault_armed, __ATOMIC_ACQUIRE) || fault_hits)
        return 0;
    ++fault_hits;
    return 1;
}

int neko_nv_sys_export_cache_boot_clean(void)
{
    return !fixture_unverified && !__atomic_load_n(&fixture_thread, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&fault_armed, __ATOMIC_ACQUIRE) &&
           neko_nv_sys_export_cache_fixture_cold();
}

static int parent_ready(void)
{
    return neko_nv_init_fixture_allowed() && neko_nv_can_sleep() &&
           neko_nv_port_base_check() && neko_nv_log_sink_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
           neko_nv_registry_boot_clean() && neko_nv_tls_native_idle() &&
           neko_nv_thread_native_idle() && !SYS_GET_INSTANCE();
}

static int snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetActiveStats(NULL, out) == NV_OK;
}

static int total_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetTotalStats(NULL, out) == NV_OK;
}

static int equal(const PORT_MEM_TRACK_ALLOCATOR_STATS *a, const PORT_MEM_TRACK_ALLOCATOR_STATS *b)
{
    return a->numAllocations == b->numAllocations &&
           a->usefulSize == b->usefulSize && a->allocatedSize == b->allocatedSize &&
           a->metaSize == b->metaSize;
}

static int same_active(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return snapshot(&now) && equal(before, &now);
}

static int same_total(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return total_snapshot(&now) && equal(before, &now);
}

static int cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return neko_nv_sys_export_cache_fixture_cold() && same_active(baseline);
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] private system memory-export cache fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int real_lock_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                            const PORT_MEM_TRACK_ALLOCATOR_STATS *live,
                            const PORT_MEM_TRACK_ALLOCATOR_STATS *total_before,
                            const PORT_MEM_TRACK_ALLOCATOR_STATS *total_live)
{
    // The actual pinned multimap constructor allocates no nodes. Exactly
    // one real RW wrapper is requested. The release profile tracks count
    // but not active bytes; cumulative requested size stays available.
    if (!portSyncRwLockSize || live->numAllocations <= baseline->numAllocations ||
        live->numAllocations - baseline->numAllocations != 1 ||
        total_live->numAllocations <= total_before->numAllocations ||
        total_live->numAllocations - total_before->numAllocations != 1 ||
        total_live->usefulSize < total_before->usefulSize ||
        total_live->usefulSize - total_before->usefulSize < portSyncRwLockSize ||
        total_live->allocatedSize <= total_before->allocatedSize)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live->usefulSize > baseline->usefulSize &&
           live->allocatedSize > baseline->allocatedSize;
#else
    return !baseline->usefulSize && !live->usefulSize &&
           baseline->metaSize == (NvLength)baseline->numAllocations * PORT_MEM_STAGING_SIZE &&
           live->metaSize == (NvLength)live->numAllocations * PORT_MEM_STAGING_SIZE &&
           baseline->allocatedSize == baseline->metaSize && live->allocatedSize == live->metaSize;
#endif
}

static int real_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS before, total_live, live;
    if (!cold(baseline) || !total_snapshot(&before))
        return fail_stage("cold/cumulative baseline");
    NV_STATUS status = neko_nv_sys_export_cache_fixture_init();
    if (status != NV_OK) {
        neko_nv_log("[nvidia] private system memory-export cache constructor status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    if (!neko_nv_sys_export_cache_fixture_live())
        return fail_stage("actual empty typed storage");
    int ok = snapshot(&live) && total_snapshot(&total_live) &&
             real_lock_growth(baseline, &live, &before, &total_live);
    if (!ok) fail_stage("actual RW active/cumulative allocation evidence");
    if (ok) {
        ok = neko_nv_sys_export_cache_fixture_duplicate() &&
             same_active(&live) && same_total(&total_live) &&
             neko_nv_sys_export_cache_fixture_lock_check() &&
             same_active(&live) && same_total(&total_live);
        if (!ok) fail_stage("duplicate construction or actual lock exclusion");
    }
    if (!neko_nv_sys_export_cache_fixture_free() || !cold(baseline))
        return fail_stage("actual typed storage retirement");
    if (!neko_nv_sys_export_cache_fixture_free() || !cold(baseline) ||
        (ok && !same_total(&total_live)))
        return fail_stage("cold duplicate retirement");
    return ok;
}

static int actual_lock_failure(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS before;
    if (!neko_nv_sys_export_cache_fixture_allowed() || !cold(baseline) ||
        !total_snapshot(&before) || __atomic_load_n(&fault_armed, __ATOMIC_ACQUIRE))
        return fail_stage("exact lock refusal admission");
    fault_hits = 0;
    __atomic_store_n(&fault_armed, 1, __ATOMIC_RELEASE);
    NV_STATUS status = neko_nv_sys_export_cache_fixture_init();
    __atomic_store_n(&fault_armed, 0, __ATOMIC_RELEASE);
    const int hit = fault_hits == 1;
    fault_hits = 0;
    if (status != NV_ERR_NO_MEMORY || !hit || !cold(baseline) || !same_total(&before)) {
        neko_nv_log("[nvidia] private system memory-export cache lock refusal status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    // This is the true rollback of the initialized empty multimap before
    // the ordinary system failure label; no backing allocation occurred.
    return neko_nv_sys_export_cache_fixture_free() && cold(baseline) && same_total(&before);
}

int neko_nv_sys_export_cache_boot_check(void)
{
    if (!parent_ready() || !neko_nv_early_assertions_clear() ||
        !neko_nv_sys_export_cache_boot_clean())
        return fail_stage("initial root-only prerequisites");
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    NvU64 owner = neko_nv_thread();
    if (!owner || !snapshot(&baseline))
        return fail_stage("outer active allocation baseline");

    fixture_unverified = NV_TRUE;
    __atomic_store_n(&fixture_thread, owner, __ATOMIC_RELEASE);
    int ok = real_cycle(&baseline) && actual_lock_failure(&baseline) &&
             real_cycle(&baseline);

    // Only a known unused exact local owner can be released on failure.
    // Never free uncertain storage or its supporting actual parent.
    if (!neko_nv_sys_export_cache_fixture_cold() &&
        (!neko_nv_sys_export_cache_fixture_live() || !neko_nv_sys_export_cache_fixture_free()))
        return fail_stage("uncertain actual typed owner retained");
    if (!cold(&baseline) || __atomic_load_n(&fault_armed, __ATOMIC_ACQUIRE) ||
        !parent_ready())
        return fail_stage("final actual cold/parent prerequisites");
    __atomic_store_n(&fixture_thread, 0, __ATOMIC_RELEASE);
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or early assertion");
    neko_nv_log("[nvidia] actual pinned private typed system memory-export cache storage, RW failure rollback and cold restart passed; no export entries or client\n");
    return 1;
}
