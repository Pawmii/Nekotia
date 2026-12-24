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

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats)
#error "native RM API lock fixture requires actual NVPort active allocator statistics"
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
    return !neko_nv_registry_check() && key_absent("ResmanDebugLevel") &&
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
    if (!cold(baseline) || neko_nv_rmapi_lock_fixture_init() != NV_OK)
        return 0;
    // Verify the actual allocated, unused lock and its real TLS slot.
    // A private probe acquires/releases the empty TLS entry only, never
    // marks the current thread as holding the RM API lock.
    int ok = neko_nv_rmapi_lock_fixture_probe(aging, unlocked, &id) &&
             id == *previous + 1;  // no other dynamic consumer in this private TLS lifetime
    PORT_MEM_TRACK_ALLOCATOR_STATS live;
    ok = ok && allocation_snapshot(&live) &&
         live.numAllocations > baseline->numAllocations &&
         live.allocatedSize > baseline->allocatedSize &&
         live.usefulSize > baseline->usefulSize;
    if (ok) {
        uint64_t same_id = 0;
        // Duplicate init cannot consume an ID, replace the actual owner,
        // change the global registry-derived policy or allocate again.
        ok = neko_nv_rmapi_lock_fixture_init() == NV_ERR_STATE_IN_USE &&
             neko_nv_rmapi_lock_fixture_probe(aging, unlocked, &same_id) &&
             same_id == id && same_allocations(&live);
    }
    // Actual destructor is admitted only for a known unused owner.
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline)) return 0;
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline)) return 0;
    if (ok) *previous = id;
    return ok;
}

static int failure_cycle(NvU32 site, const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                         uint64_t *previous)
{
    if (!cold(baseline) || !arm_fault(site)) return 0;
    NV_STATUS status = neko_nv_rmapi_lock_fixture_init();
    int hit = disarm_fault();
    // The TLS fault is the documented logical ID-exhaustion result at
    // this site, after an actual RW lock allocation. It is NOT simulated
    // heap allocation and does not change the actual TLS counter.
    if (status != NV_ERR_INSUFFICIENT_RESOURCES || !hit || !cold(baseline)) {
        (void)neko_nv_rmapi_lock_fixture_free();
        return 0;
    }
    if (!neko_nv_rmapi_lock_fixture_free() || !cold(baseline)) return 0;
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
        return 0;

    PORT_MEM_TRACK_ALLOCATOR_STATS outer, baseline;
    uint64_t previous = TLS_ENTRY_ID_DYNAMIC;
    if (!allocation_snapshot(&outer)) return 0;
    fixture_unverified = NV_TRUE;
    int registry_owned = neko_nv_registry_start();
    int tls_owned = 0;
    int ok = 0;
    if (!registry_owned || !neko_nv_registry_check() || !lock_keys_absent() ||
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
    if (registry_owned && !neko_nv_registry_stop())
        return 0;
    if (!registry_absent() || !same_allocations(&outer))
        return 0;
    fixture_unverified = NV_FALSE;
    if (!ok || !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear())
        return 0;
    neko_nv_log("[nvidia] actual pinned RM API lock registry, RW allocation rollback, simulated TLS ID exhaustion and monotonic restart passed; no RM API lock acquired or OBJSYS\n");
    return 1;
}
