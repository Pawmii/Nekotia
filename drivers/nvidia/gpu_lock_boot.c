// Genuine earliest no-device global GPU-lock registry lifetime from the
// pinned RM startup path. The actual initialization and destructor are
// retained vendor functions; this fixture never acquires any GPU lock.
#include "core/core.h"
#include "core/locks.h"
#include "gpu_lock_boot.h"
#include "rm_locks_boot.h"
#include "core/system.h"
#include "registry_boot.h"
#include "native_init_patch.h"
#include "rm_start.h"
#include "port.h"
#include "log.h"
#include "bridge.h"

// Only the private prepublication integration owner may arm its exact
// one-shot test fault. No global allocator hook or user-controlled input.
static NvU64 fault_thread;
static NvU32 fault_site, fault_hits;
// A mismatched actual allocation snapshot means that even an apparently
// empty singleton cannot establish safe base teardown. Keep the base.
static NvBool fixture_unverified;

int neko_nv_gpu_lock_alloc_fault(uint32_t site)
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
        neko_nv_rm_locks_native_owned() || !neko_nv_gpu_lock_native_idle())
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

int neko_nv_gpu_lock_boot_clean(void)
{
    // The loader serializes this with all fixture and global lifecycle entry.
    return !fixture_unverified &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           !neko_nv_rm_locks_native_owned() && neko_nv_gpu_lock_native_idle();
}

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native GPU-lock fixture requires actual NVPort active and cumulative allocator statistics"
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

static int verify_cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return !neko_nv_rm_locks_native_owned() &&
           neko_nv_gpu_lock_native_idle() && same_allocations(baseline);
}

// Release NVPort tracks active counts even without a block-size header.
// Its activeSize is then always zero and allocatedSize is only metadata.
// Total requested bytes are counted unconditionally. Require both
// independent real observations instead of impossibly requiring live
// active-byte growth in this pinned native release profile.
static int active_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                         const PORT_MEM_TRACK_ALLOCATOR_STATS *live)
{
    if (live->numAllocations < before->numAllocations ||
        live->numAllocations - before->numAllocations < 2)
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

static int total_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                        const PORT_MEM_TRACK_ALLOCATOR_STATS *after,
                        NvU32 count, NvLength bytes)
{
    return bytes && after->numAllocations >= before->numAllocations &&
           after->numAllocations - before->numAllocations >= count &&
           after->usefulSize >= before->usefulSize &&
           after->usefulSize - before->usefulSize >= bytes &&
           after->allocatedSize > before->allocatedSize;
}

static int fail_stage(const char *stage)
{
    neko_nv_log("[nvidia] global GPU-lock fixture failed: ");
    neko_nv_log(stage);
    neko_nv_log("\n");
    return 0;
}

static int wrapper_parent_ready(void)
{
    return !SYS_GET_INSTANCE() && neko_nv_init_fixture_allowed() &&
           neko_nv_can_sleep() && neko_nv_port_base_check() &&
           neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
           neko_nv_control_events_absent() && neko_nv_registry_boot_clean() &&
           neko_nv_tls_native_idle() && neko_nv_thread_native_idle();
}

// The digest-pinned native basic lock model's original legacy semaphore
// and metering macros do not evaluate pSys. The actual compiled wrapper
// has no SYS read (only real GPU-lock registry calls/receipt). Pass a
// literal NULL only in this private, actual SYS-absent fixture.
static NV_STATUS actual_init(NvBool via_wrapper)
{
    if (!via_wrapper) return rmGpuLockInfoInit();
    if (!wrapper_parent_ready()) return NV_ERR_INVALID_STATE;
    return rmLocksAlloc(NULL);
}

static void actual_destroy(NvBool via_wrapper)
{
    if (!via_wrapper) rmGpuLockInfoDestroy();
    else if (wrapper_parent_ready()) rmLocksFree(NULL);
}

static int actual_empty_owner(NvBool via_wrapper)
{
    return neko_nv_gpu_lock_native_empty_ready() &&
           (neko_nv_rm_locks_native_owned() != 0) == (via_wrapper != 0);
}

// Retire only a verified unused actual owner. A direct inner fixture
// never adopts/destroys the outer wrapper's actual owner, or vice versa.
static void retire_if_empty(NvBool via_wrapper)
{
    if (actual_empty_owner(via_wrapper))
        actual_destroy(via_wrapper);
}

static int real_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, NvBool via_wrapper)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before;
    NvLength requested = portSyncSpinlockSize + portSyncSemaphoreSize;
    if (!verify_cold(baseline) || !total_snapshot(&total_before) ||
        !portSyncSpinlockSize || !portSyncSemaphoreSize || requested < portSyncSpinlockSize)
        return fail_stage("cold/cumulative baseline or native lock sizes");
    NV_STATUS status = actual_init(via_wrapper);
    if (status != NV_OK) {
        neko_nv_log("[nvidia] global GPU-lock fixture constructor status ");
        neko_nv_log_number(status);
        neko_nv_log("\n");
        return 0;
    }
    if (!actual_empty_owner(via_wrapper))
        return fail_stage("actual empty owner");
    PORT_MEM_TRACK_ALLOCATOR_STATS live, total_live;
    int measured = allocation_snapshot(&live) && total_snapshot(&total_live);
    // Both genuine wrappers allocate at least their actual NVPort sizes;
    // their native OS objects and lock state remain owned by NVPort.
    int ok = measured && active_growth(baseline, &live) &&
             total_growth(&total_before, &total_live, 2, requested);
    if (!ok) {
        fail_stage("live active/cumulative allocation evidence");
        if (measured) {
            neko_nv_log("[nvidia] global GPU-lock fixture active allocation count before/after ");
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
    if (ok) {
        // Duplicate construction must neither replace the existing actual
        // owner nor consume even a cumulative tracked allocation.
        ok = actual_init(via_wrapper) == NV_ERR_STATE_IN_USE &&
             actual_empty_owner(via_wrapper) && same_allocations(&live) &&
             same_total(&total_live);
        if (!ok) fail_stage("duplicate construction changed real owner/counters");
    }
    retire_if_empty(via_wrapper);
    if (!verify_cold(baseline)) return fail_stage("destructor did not restore active baseline");
    // An already retired singleton must tolerate redundant destruction
    // without freeing anything a second time.
    actual_destroy(via_wrapper);
    if (!verify_cold(baseline) || (ok && !same_total(&total_live)))
        return fail_stage("duplicate destruction changed active/cumulative baseline");
    return ok;
}

static int failure_cycle(NvU32 site, NV_STATUS expected,
                         const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, NvBool via_wrapper)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_after;
    if (!verify_cold(baseline) || !total_snapshot(&total_before) || !arm_fault(site))
        return fail_stage("cold fault admission/baseline");
    NV_STATUS status = actual_init(via_wrapper);
    int hit = disarm_fault();
    int cold = verify_cold(baseline);
    int measured = total_snapshot(&total_after);
    // Fault at spin allocation consumes no wrapper; at semaphore
    // allocation it must have created and rolled back the actual spin.
    int totals_ok = measured &&
        (site == NEKO_NV_GPU_LOCK_SPIN ? equal_stats(&total_before, &total_after) :
         total_growth(&total_before, &total_after, 1, portSyncSpinlockSize));
    if (status != expected || !hit || !cold || !totals_ok) {
        neko_nv_log("[nvidia] global GPU-lock fixture fault site/status/hit/cold/cumulative ");
        neko_nv_log_number(site);
        neko_nv_log("/");
        neko_nv_log_number(status);
        neko_nv_log("/");
        neko_nv_log_number(hit != 0);
        neko_nv_log("/");
        neko_nv_log_number(cold != 0);
        neko_nv_log("/");
        neko_nv_log_number(totals_ok != 0);
        neko_nv_log("\n");
        // Only a well-formed unused actual owner may be retired on error;
        // the outer fixture checks the original allocator snapshot again.
        retire_if_empty(via_wrapper);
        return 0;
    }
    actual_destroy(via_wrapper);  // failed init has no owner; must remain cold
    return verify_cold(baseline) && same_total(&total_after) && real_cycle(baseline, via_wrapper);
}

int neko_nv_gpu_lock_boot_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_early_assertions_clear() || !neko_nv_gpu_lock_boot_clean() || !neko_nv_port_base_check() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_control_events_absent())
        return fail_stage("initial private root-only prerequisites");
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!allocation_snapshot(&baseline)) return fail_stage("active allocation baseline");
    fixture_unverified = NV_TRUE;
    int ok = real_cycle(&baseline, NV_FALSE) &&
             failure_cycle(NEKO_NV_GPU_LOCK_SPIN, NV_ERR_INSUFFICIENT_RESOURCES, &baseline, NV_FALSE) &&
             failure_cycle(NEKO_NV_GPU_LOCK_ALLOC_SEM, NV_ERR_NO_MEMORY, &baseline, NV_FALSE);
    if (!verify_cold(&baseline) ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return fail_stage("final cold ownership/baseline");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle())
        return fail_stage("cycle result or final private prerequisites");
    neko_nv_log("[nvidia] actual pinned global GPU-lock registry allocation failures, rollback and restart passed (cases 2); no GPU locks acquired or OBJSYS\n");
    return 1;
}


// The wrapper must not adopt an independent direct actual registry owner or
// consume it through an unowned wrapper destructor.
static int independent_inner_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before, total_live, live;
    NvLength requested = portSyncSpinlockSize + portSyncSemaphoreSize;
    if (!verify_cold(baseline) || !total_snapshot(&total_before) ||
        !portSyncSpinlockSize || !portSyncSemaphoreSize || requested < portSyncSpinlockSize)
        return fail_stage("independent inner baseline");
    if (actual_init(NV_FALSE) != NV_OK || !actual_empty_owner(NV_FALSE))
        return fail_stage("independent actual registry constructor");
    int ok = allocation_snapshot(&live) && total_snapshot(&total_live) &&
             active_growth(baseline, &live) &&
             total_growth(&total_before, &total_live, 2, requested);
    if (ok) {
        // Real wrapper must reject an inner actual owner WITHOUT adopting
        // it. Only call unowned wrapper Free if the actual receipt is still
        // unowned; a surprising adoption is quarantined, not blindly freed.
        NV_STATUS status = actual_init(NV_TRUE);
        if (!neko_nv_rm_locks_native_owned())
            actual_destroy(NV_TRUE);
        ok = status == NV_ERR_STATE_IN_USE && actual_empty_owner(NV_FALSE) &&
             same_allocations(&live) && same_total(&total_live);
        if (!ok) fail_stage("wrapper adopted or retired independent actual owner");
    }
    retire_if_empty(NV_FALSE);
    if (!verify_cold(baseline)) return fail_stage("independent owner retirement baseline");
    return ok;
}

int neko_nv_rm_locks_boot_check(void)
{
    if (!wrapper_parent_ready() || !neko_nv_early_assertions_clear() ||
        !neko_nv_gpu_lock_boot_clean())
        return fail_stage("initial native wrapper prerequisites");
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!allocation_snapshot(&baseline))
        return fail_stage("native wrapper allocation baseline");
    fixture_unverified = NV_TRUE;
    int ok = independent_inner_cycle(&baseline) && real_cycle(&baseline, NV_TRUE) &&
             failure_cycle(NEKO_NV_GPU_LOCK_SPIN, NV_ERR_INSUFFICIENT_RESOURCES, &baseline, NV_TRUE) &&
             failure_cycle(NEKO_NV_GPU_LOCK_ALLOC_SEM, NV_ERR_NO_MEMORY, &baseline, NV_TRUE);
    if (!verify_cold(&baseline) || !wrapper_parent_ready() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return fail_stage("final actual wrapper/inner/parent prerequisites");
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_early_assertions_clear())
        return fail_stage("wrapper cycle result or early assertion");
    neko_nv_log("[nvidia] actual pinned native RM locks wrapper receipt, duplicate/independent-owner refusal, rollback and cold restart passed; no GPU locks acquired or OBJSYS\n");
    return 1;
}
