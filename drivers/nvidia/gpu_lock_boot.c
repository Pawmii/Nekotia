// Genuine earliest no-device global GPU-lock registry lifetime from the
// pinned RM startup path. The actual initialization and destructor are
// retained vendor functions; this fixture never acquires any GPU lock.
#include "core/core.h"
#include "core/locks.h"
#include "gpu_lock_boot.h"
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
        !neko_nv_gpu_lock_native_idle())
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
           neko_nv_gpu_lock_native_idle();
}

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats)
#error "native GPU-lock lifecycle fixture requires actual NVPort active allocator statistics"
#endif
static int allocation_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetActiveStats(NULL, out) == NV_OK;
}

static int same_allocations(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return allocation_snapshot(&now) && now.numAllocations == before->numAllocations &&
           now.allocatedSize == before->allocatedSize && now.usefulSize == before->usefulSize &&
           now.metaSize == before->metaSize;
}

static int verify_cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return neko_nv_gpu_lock_native_idle() && same_allocations(baseline);
}

// Retire only a verified unused actual owner. If ownership is uncertain,
// leave it and fail rather than freeing an unknown partial state.
static void retire_if_empty(void)
{
    if (neko_nv_gpu_lock_native_empty_ready())
        rmGpuLockInfoDestroy();
}

static int real_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    if (!verify_cold(baseline)) return 0;
    if (rmGpuLockInfoInit() != NV_OK) return 0;
    if (!neko_nv_gpu_lock_native_empty_ready()) return 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS live;
    // Both genuine NVPort wrappers are allocated from the native tracked
    // allocator. Their OS objects and lock state remain owned by NVPort.
    int ok = allocation_snapshot(&live) &&
             live.numAllocations > baseline->numAllocations &&
             live.numAllocations - baseline->numAllocations >= 2 &&
             live.allocatedSize > baseline->allocatedSize &&
             live.usefulSize > baseline->usefulSize;
    if (ok) {
        // Global duplicate construction must neither consume nor replace
        // the existing actual owner or any of its tracked allocations.
        ok = rmGpuLockInfoInit() == NV_ERR_STATE_IN_USE &&
             neko_nv_gpu_lock_native_empty_ready() && same_allocations(&live);
    }
    retire_if_empty();
    if (!verify_cold(baseline)) return 0;
    // An already retired singleton must tolerate redundant destruction
    // without freeing anything a second time.
    rmGpuLockInfoDestroy();
    return ok && verify_cold(baseline);
}

static int failure_cycle(NvU32 site, NV_STATUS expected,
                         const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    if (!verify_cold(baseline) || !arm_fault(site)) return 0;
    NV_STATUS status = rmGpuLockInfoInit();
    int hit = disarm_fault();
    if (status != expected || !hit || !verify_cold(baseline)) {
        // Only a well-formed unused actual owner may be retired on error;
        // the outer fixture checks the original allocator snapshot again.
        retire_if_empty();
        return 0;
    }
    rmGpuLockInfoDestroy();  // failed init has no owner; must remain cold
    return verify_cold(baseline) && real_cycle(baseline);
}

int neko_nv_gpu_lock_boot_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_early_assertions_clear() || !neko_nv_gpu_lock_boot_clean() || !neko_nv_port_base_check() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_control_events_absent())
        return 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!allocation_snapshot(&baseline)) return 0;
    fixture_unverified = NV_TRUE;
    int ok = real_cycle(&baseline) &&
             failure_cycle(NEKO_NV_GPU_LOCK_SPIN, NV_ERR_INSUFFICIENT_RESOURCES, &baseline) &&
             failure_cycle(NEKO_NV_GPU_LOCK_ALLOC_SEM, NV_ERR_NO_MEMORY, &baseline);
    if (!verify_cold(&baseline) ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE))
        return 0;
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle())
        return 0;
    neko_nv_log("[nvidia] actual pinned global GPU-lock registry allocation failures, rollback and restart passed (cases 2); no GPU locks acquired or OBJSYS\n");
    return 1;
}
