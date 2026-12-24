// Actual first rmapiInitialize substage, independent of client/API admission.
// Private fixture owns a real temporary registry and TLS reference, and the
// actual static vendor lock constructor. No RM API lock is ever acquired.
#include "core/core.h"
#include "os/os.h"
#include "nvrm_registry.h"
#include "tls/tls.h"
#include "rmapi_lock_boot.h"
#include "native_init_patch.h"
#include "registry_boot.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

static NvU64 fault_thread;
static NvU32 fault_site, fault_hits;
// Retain the private startup owner if actual allocation/lifetime evidence
// does not establish safe teardown. Never reuse uncertain module state.
static NvBool fixture_unverified;

int neko_nv_rmapi_lock_fault(uint32_t site)
{
    NvU64 owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!owner || owner != neko_nv_thread() || neko_nv_in_irq() ||
        site != fault_site || fault_hits)
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site)
{
    if (__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) ||
        !neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_rmapi_lock_fixture_cold())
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

int neko_nv_rmapi_lock_boot_clean(void)
{
    return !fixture_unverified &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           neko_nv_rmapi_lock_native_idle();
}

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native RM API lock fixture requires actual NVPort active and cumulative allocator statistics"
#endif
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

// Release profile tracks active count without a block-size header. Its
// active usefulSize is therefore zero, not an allocation failure.
// Cumulative requested bytes remain tracked unconditionally.
static int active_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                         const PORT_MEM_TRACK_ALLOCATOR_STATS *live)
{
    if (live->numAllocations <= before->numAllocations)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live->allocatedSize > before->allocatedSize && live->usefulSize > before->usefulSize;
#else
    return !before->usefulSize && !live->usefulSize &&
           before->metaSize == (NvLength)before->numAllocations * PORT_MEM_STAGING_SIZE &&
           live->metaSize == (NvLength)live->numAllocations * PORT_MEM_STAGING_SIZE &&
           before->allocatedSize == before->metaSize && live->allocatedSize == live->metaSize;
#endif
}

static int total_rw_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                          const PORT_MEM_TRACK_ALLOCATOR_STATS *after)
{
    return portSyncRwLockSize && after->numAllocations > before->numAllocations &&
           after->usefulSize >= before->usefulSize &&
           after->usefulSize - before->usefulSize >= portSyncRwLockSize &&
           after->allocatedSize > before->allocatedSize;
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] RM API lock fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

// Exact global RM registry, not NBSI, with a sentinel proving that an
// absent key did not return an invented default value.
static int key_absent(const char *key)
{
    NvU32 value = 0x12345678u;
    return osReadRegistryDwordBase(NULL, key, &value) == NV_ERR_GENERIC &&
           value == 0x12345678u;
}

static int key_value(const char *key, NvU32 expected)
{
    NvU32 value = 0x12345678u;
    return osReadRegistryDwordBase(NULL, key, &value) == NV_OK && value == expected;
}

static int lock_keys_absent(void)
{
    return key_absent(NV_REG_STR_RM_LOCKING_LOW_PRIORITY_AGING) &&
           key_absent(NV_REG_STR_RM_PARAM_COPY_NO_LOCK);
}

static int registry_absent(void)
{
    return neko_nv_registry_boot_clean() && key_absent("ResmanDebugLevel") &&
           lock_keys_absent();
}

static int cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return neko_nv_rmapi_lock_fixture_cold() && same_allocations(baseline);
}

static int real_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                      NvU32 aging, int unlocked, uint64_t *previous)
{
    uint64_t id = 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before;
    if (!cold(baseline) || !total_snapshot(&total_before) || !portSyncRwLockSize)
        return fail_stage("cold/cumulative baseline or native RW size");
    NV_STATUS status = neko_nv_rmapi_lock_fixture_init();
    if (status != NV_OK) {
        neko_nv_log("[nvidia] RM API lock fixture constructor status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    // Measure actual constructor BEFORE any lazy per-thread TLS probe.
    // This proves the live RW wrapper itself, not transient probe entries.
    PORT_MEM_TRACK_ALLOCATOR_STATS live, total_live;
    int measured = allocation_snapshot(&live) && total_snapshot(&total_live);
    int ok = measured && active_growth(baseline, &live) &&
             total_rw_growth(&total_before, &total_live);
    if (!ok) {
        fail_stage("live active/cumulative allocation evidence");
        if (measured) {
            neko_nv_log("[nvidia] RM API lock fixture active allocation count before/after ");
            neko_nv_log_number(baseline->numAllocations);
            neko_nv_log("/");
            neko_nv_log_number(live.numAllocations);
            neko_nv_log("; cumulative count before/after ");
            neko_nv_log_number(total_before.numAllocations);
            neko_nv_log("/");
            neko_nv_log_number(total_live.numAllocations);
            neko_nv_log("; active-byte tracking ");
            neko_nv_log_number(PORT_MEM_TRACK_ALLOC_SIZE ? 1 : 0);
            neko_nv_log("\n");
        }
    }
    // Verify the real unused lock/slot and actual contiguous logical ID.
    // A private probe acquires/releases the TLS entry only, never marks
    // the current thread as holding the RM API lock.
    if (ok) {
        ok = neko_nv_rmapi_lock_fixture_probe(aging, unlocked, &id) &&
             id == *previous + 1 && same_allocations(&live);
        if (!ok) fail_stage("actual empty TLS slot/policy/contiguous ID");
    }
    if (ok) {
        uint64_t same_id = 0;
        PORT_MEM_TRACK_ALLOCATOR_STATS total_before_duplicate;
        // Duplicate init cannot consume an ID, replace the real owner,
        // change policy or consume even a cumulative allocation. Keep the
        // transient second TLS probe outside that counter comparison.
        ok = total_snapshot(&total_before_duplicate) &&
             neko_nv_rmapi_lock_fixture_init() == NV_ERR_STATE_IN_USE &&
             same_total(&total_before_duplicate) &&
             neko_nv_rmapi_lock_fixture_probe(aging, unlocked, &same_id) &&
             same_id == id && same_allocations(&live);
        if (!ok) fail_stage("duplicate construction or slot identity");
    }
    // Actual destructor is admitted only for a known unused owner.
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline))
        return fail_stage("destructor did not restore active baseline");
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline))
        return fail_stage("duplicate destruction did not preserve baseline");
    if (ok) *previous = id;
    return ok;
}

static int failure_cycle(NvU32 site, const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                         uint64_t *previous)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_after;
    if (!cold(baseline) || !total_snapshot(&total_before) || !arm_fault(site))
        return fail_stage("cold fault admission/baseline");
    NV_STATUS status = neko_nv_rmapi_lock_fixture_init();
    int hit = disarm_fault();
    int is_cold = cold(baseline);
    int measured = total_snapshot(&total_after);
    // The TLS fault is documented logical ID exhaustion at this site.
    // It does not exhaust/reset the real TLS namespace; cumulative
    // statistics prove the actual prior RW lock allocation and rollback.
    int totals_ok = measured &&
        (site == NEKO_NV_RMAPI_LOCK_RW_ALLOC ? equal_stats(&total_before, &total_after) :
         total_rw_growth(&total_before, &total_after));
    if (status != NV_ERR_INSUFFICIENT_RESOURCES || !hit || !is_cold || !totals_ok) {
        neko_nv_log("[nvidia] RM API lock fixture fault site/status/hit/cold/cumulative ");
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
        (void)neko_nv_rmapi_lock_fixture_free();
        return 0;
    }
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline) || !same_total(&total_after))
        return fail_stage("cold destruction after exact failure");
    return real_cycle(baseline, 0, 1, previous);
}

int neko_nv_rmapi_lock_boot_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_early_assertions_clear() || !neko_nv_rmapi_lock_boot_clean() ||
        !neko_nv_rmapi_lock_fixture_cold() || !neko_nv_tls_native_idle() ||
        !neko_nv_thread_native_idle() || !neko_nv_port_base_check() ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_control_events_absent() || !registry_absent())
        return fail_stage("initial private root-only prerequisites");

    PORT_MEM_TRACK_ALLOCATOR_STATS outer, baseline;
    uint64_t previous = TLS_ENTRY_ID_DYNAMIC;
    if (!allocation_snapshot(&outer)) return fail_stage("outer active allocation baseline");
    fixture_unverified = NV_TRUE;
    int registry_owned = neko_nv_registry_start();
    uint64_t registry_generation = registry_owned ? neko_nv_registry_native_generation() : 0;
    int tls_owned = 0;
    int ok = 0;
    if (!registry_owned || !registry_generation || !neko_nv_registry_check() || !lock_keys_absent() ||
        !allocation_snapshot(&baseline))
        goto cleanup;

    // Actual missing TLS prerequisite, without creating an RW lock or
    // triggering an assertion from calling the TLS allocator out of order.
    if (neko_nv_rmapi_lock_fixture_init() != NV_ERR_INVALID_STATE ||
        !cold(&baseline))
        goto cleanup;

    if (tlsInitialize() != NV_OK) goto cleanup;
    tls_owned = 1;
    if (neko_nv_tls_native_refs() != 1 || !neko_nv_tls_native_ready() ||
        !allocation_snapshot(&baseline))
        goto cleanup;

    // Actual default policy, actual tracked lock lifetime and two exact
    // one-shot failures, followed each time by a real new monotonic ID.
    if (!real_cycle(&baseline, 0, 1, &previous) ||
        !failure_cycle(NEKO_NV_RMAPI_LOCK_RW_ALLOC, &baseline, &previous) ||
        !failure_cycle(NEKO_NV_RMAPI_LOCK_TLS_ID, &baseline, &previous))
        goto cleanup;

    // These two private fixed keys are never user-writable. Verify the
    // actual policy read (including aging that the original memset lost)
    // on a stricter copy-lock setting. This entire temporary registry is
    // destroyed before any actual server/client or normal driver phase.
    if (osWriteRegistryDword(NULL, NV_REG_STR_RM_LOCKING_LOW_PRIORITY_AGING, 3) != NV_OK ||
        osWriteRegistryDword(NULL, NV_REG_STR_RM_PARAM_COPY_NO_LOCK, 0) != NV_OK ||
        !key_value(NV_REG_STR_RM_LOCKING_LOW_PRIORITY_AGING, 3) ||
        !key_value(NV_REG_STR_RM_PARAM_COPY_NO_LOCK, 0) ||
        !allocation_snapshot(&baseline) ||
        !real_cycle(&baseline, 3, 0, &previous))
        goto cleanup;
    ok = 1;

cleanup:
    // A failed test may retire a verified unused actual lock. Never clear
    // uncertain ownership or release its supporting TLS/registry/base.
    if (!neko_nv_rmapi_lock_fixture_cold() &&
        !neko_nv_rmapi_lock_fixture_free())
        return 0;
    if (!neko_nv_rmapi_lock_fixture_cold() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    if (tls_owned) {
        if (neko_nv_tls_native_refs() != 1 || !neko_nv_tls_native_ready())
            return 0;
        tlsShutdown();
    }
    if (!neko_nv_tls_native_idle() || !neko_nv_thread_native_idle())
        return 0;
    if (registry_owned &&
        (!registry_generation || neko_nv_registry_native_generation() != registry_generation ||
         !neko_nv_registry_stop()))
        return 0;  // never adopt/destroy a different actual registry owner
    if (!registry_absent() || !same_allocations(&outer))
        return 0;
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear())
        return fail_stage("cycle result or final private prerequisites");
    neko_nv_log("[nvidia] actual pinned RM API lock registry, RW allocation rollback, simulated TLS ID exhaustion and monotonic restart passed; no RM API lock acquired or OBJSYS\n");
    return 1;
}
