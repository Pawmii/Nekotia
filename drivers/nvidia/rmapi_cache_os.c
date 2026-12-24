// Actual earliest RMAPI control-cache constructor/free fixture, before
// OBJSYS, clients or resource-control authorization. It creates no cache
// entries and never executes a control, GPU or policy operation.
#include <nv.h>
#include "nvport/nvport.h"
#include "core/system.h"
#include "os/os.h"
#include "nvrm_registry.h"
#include "rmapi/rmapi.h"
#include "ctrl/ctrl0000/ctrl0000system.h"
#include "bridge.h"
#include "port.h"
#include "rm_start.h"
#include "registry_boot.h"
#include "native_init_patch.h"
#include "rmapi_cache_os.h"

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || \
    !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "Actual native RMAPI cache fixture requires genuine NvPort active and cumulative allocation tracking"
#endif

static NvU64 fault_thread;
static NvU32 fault_hits;
static NvBool fixture_verified;
static NvBool fixture_unverified; // no parent teardown while true

int neko_nv_rmapi_cache_alloc_fault(void)
{
    // Only the particular admitted boot thread's single actual allocation
    // site. Production or any other caller receives the true allocator.
    const NvU64 armed = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!armed || armed != neko_nv_thread() || neko_nv_in_irq() || fault_hits ||
        !neko_nv_init_fixture_allowed()) return 0;
    ++fault_hits;
    return 1;
}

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

int neko_nv_rmapi_cache_boot_clean(void)
{
    return !fixture_unverified &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           neko_nv_rmapi_cache_native_idle();
}

static int real_allocation_growth(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                                  const PORT_MEM_TRACK_ALLOCATOR_STATS *live,
                                  const PORT_MEM_TRACK_ALLOCATOR_STATS *total_before)
{
    // NvPort release builds without per-allocation size metadata track
    // active counts, not active useful bytes. Cumulative size/count are
    // still updated by _portMemCounterInc in the pinned implementation.
    // Do not change the build profile or mistake untracked zeros for leaks.
    if (live->numAllocations <= baseline->numAllocations) return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    if (live->usefulSize <= baseline->usefulSize ||
        live->allocatedSize <= baseline->allocatedSize) return 0;
#else
    if (live->usefulSize != baseline->usefulSize ||
        live->allocatedSize != live->usefulSize + live->metaSize) return 0;
#endif
    PORT_MEM_TRACK_ALLOCATOR_STATS total;
    return portMemExTrackingGetTotalStats(NULL, &total) == NV_OK &&
           total.numAllocations > total_before->numAllocations &&
           total.usefulSize > total_before->usefulSize &&
           total.allocatedSize > total_before->allocatedSize;
}

static NvU32 actual_expected_mode(void)
{
    // Exact pinned constructor's mode decision. The actual global registry
    // is initialized and checked by this fixture; no key or value is added,
    // overridden or substituted. A NULL-GPU NBSI fallback cannot succeed.
#if defined(DEBUG)
    NvU32 expected = NV0000_CTRL_SYSTEM_RMCTRL_CACHE_MODE_CTRL_MODE_VERIFY_ONLY;
#else
    NvU32 expected = NV0000_CTRL_SYSTEM_RMCTRL_CACHE_MODE_CTRL_MODE_ENABLE;
#endif
    NvU32 mode = 0;
    if (osReadRegistryDwordBase(NULL, NV_REG_STR_RM_CACHEABLE_CONTROLS, &mode) == NV_OK)
        expected = mode;
    return expected;
}

static int fail_actual_lock(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    const NvU64 thread = neko_nv_thread();
    if (!thread || !neko_nv_rmapi_cache_native_idle() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE)) return 0;
    fault_hits = 0;
    __atomic_store_n(&fault_thread, thread, __ATOMIC_RELEASE);
    NV_STATUS status = rmapiControlCacheInit();
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    const int exact_hit = fault_hits == 1;
    fault_hits = 0;
    if (status == NV_OK && neko_nv_rmapi_cache_native_empty_owned())
        rmapiControlCacheFree(); // an unexpected real successful own constructor only
    return exact_hit && status == NV_ERR_NO_MEMORY &&
           neko_nv_rmapi_cache_native_idle() && same_allocations(baseline);
}

static int actual_empty_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, NvU32 expected_mode)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before;
    if (!neko_nv_rmapi_cache_native_idle() ||
        portMemExTrackingGetTotalStats(NULL, &total_before) != NV_OK ||
        rmapiControlCacheInit() != NV_OK)
        return 0;
    // Never blindly destroy an unexpected or uncertain partial owner.
    if (!neko_nv_rmapi_cache_native_empty_owned()) return 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS live;
    int ok = rmapiControlCacheGetMode() == expected_mode &&
             allocation_snapshot(&live) && real_allocation_growth(baseline, &live, &total_before);
    if (ok)
        ok = rmapiControlCacheInit() == NV_ERR_INVALID_STATE &&
             rmapiControlCacheGetMode() == expected_mode &&
             same_allocations(&live) && neko_nv_rmapi_cache_native_lock_check() &&
             same_allocations(&live);
    if (!neko_nv_rmapi_cache_native_empty_owned()) return 0;
    // Exact existing vendor destructor drains and destroys the real
    // map/multimap, then the real underlying NVPort RW-lock allocation.
    rmapiControlCacheFree();
    if (!neko_nv_rmapi_cache_native_idle() || !same_allocations(baseline)) return 0;
    rmapiControlCacheFree(); // duplicate cold release consumes nothing
    return ok && neko_nv_rmapi_cache_native_idle() && same_allocations(baseline);
}

int neko_nv_rmapi_cache_fixture(void)
{
    fixture_verified = NV_FALSE;
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() ||
        !neko_nv_port_base_check() || SYS_GET_INSTANCE() ||
        !neko_nv_early_assertions_clear() || !neko_nv_rmapi_cache_boot_clean() ||
        !neko_nv_registry_boot_clean()) return 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS before_registry, baseline;
    if (!allocation_snapshot(&before_registry)) return 0;
    // From before any real registry allocation until objectively complete
    // native cache/registry retirement and the exact outer active baseline.
    // A failed registry constructor may be clean; don't assume or force it.
    fixture_unverified = NV_TRUE;
    // An actually absent registry is an unmet mandatory root prerequisite,
    // not an optional key lookup failure. No mutation or allocation allowed.
    const NvU32 cold_mode = rmapiControlCacheGetMode();
    const NV_STATUS absent_status = rmapiControlCacheInit();
    if (!neko_nv_rmapi_cache_native_idle() ||
        !neko_nv_registry_boot_clean() || !same_allocations(&before_registry))
        return 0; // actual ownership remains uncertain
    if (absent_status != NV_ERR_INVALID_STATE || rmapiControlCacheGetMode() != cold_mode) {
        fixture_unverified = NV_FALSE; // failed check, but no actual owner left
        return 0;
    }
    const int registry_owned = neko_nv_registry_start();
    const uint64_t generation = registry_owned ? neko_nv_registry_native_generation() : 0;
    int ok = registry_owned && generation && neko_nv_registry_check() && allocation_snapshot(&baseline);
    if (ok) {
        const NvU32 mode = actual_expected_mode();
        ok = fail_actual_lock(&baseline) &&
             actual_empty_cycle(&baseline, mode) &&
             actual_empty_cycle(&baseline, mode) &&
             neko_nv_registry_check() && same_allocations(&baseline);
    }
    // The fixture owns its actual private global registry. Never release
    // its upstream parent on uncertain cache ownership; the module's
    // root-only handoff must confirm boot_clean before base teardown.
    if (!neko_nv_rmapi_cache_native_idle() ||
        __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE)) return 0;
    if (registry_owned &&
        (!generation || generation != neko_nv_registry_native_generation() ||
         !neko_nv_registry_stop()))
        return 0; // never release a different registry generation
    if (!neko_nv_registry_boot_clean() || !same_allocations(&before_registry))
        return 0;
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear())
        return 0;
    fixture_verified = NV_TRUE;
    if (fixture_verified)
        neko_nv_log("[nvidia] actual pinned empty RMAPI control-cache allocation, lock failure rollback and cold restart verified; no cache entries or RM clients\n");
    return fixture_verified;
}

int neko_nv_rmapi_cache_fixture_status(void)
{
    // Historical private root-only result, not a live cache/root ready bit.
    return fixture_verified && neko_nv_rmapi_cache_boot_clean() &&
           neko_nv_early_assertions_clear();
}
