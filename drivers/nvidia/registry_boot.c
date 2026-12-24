// Native bootstrap of the actual upstream global RM registry. Keep Linux
// module parameters at their pinned vendor defaults, not a second set of
// independently maintained keys or values. No user registry write API.
#include "core/core.h"
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#define NV_DEFINE_REGISTRY_KEY_TABLE
// Upstream nv_parm_t.name predates const-correctness. Never mutate the names.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdiscarded-qualifiers"
#endif
#include <nv-reg.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "bridge.h"
#include "port.h"
#include "rm_start.h"
#include "native_init_patch.h"
#include "registry_boot.h"

// The raw vendor constructor may own a different actual registry generation.
// This receipt identifies only our staged probe's successful acquisition.
// Global construction and destruction are serialized by the native loader.
static uint64_t staged_generation;
static NvBool fixture_unverified;
// Private one-shot fault, specific owner/site and ordinal. The actual
// allocator is not globally replaced or affected by the fixture.
static uint64_t fault_thread;
static uint32_t fault_site, fault_ordinal, fault_seen, fault_hits;

int neko_nv_registry_alloc_fault(uint32_t site)
{
    uint64_t owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!owner || owner != neko_nv_thread() || neko_nv_in_irq() ||
        site != fault_site || fault_hits)
        return 0;
    if (fault_seen++ != fault_ordinal)
        return 0;
    ++fault_hits;
    return 1;
}

static NvU32 default_count(void)
{
    NvU32 count = 0;
    for (const nv_parm_t *e = nv_parms; e->name; ++e)
        ++count;
    return count;
}

static int check_defaults(void)
{
    NvU32 count = 0;
    NvU32 value;
    for (const nv_parm_t *e = nv_parms; e->name; ++e) {
        if (osReadRegistryDwordBase(NULL, e->name, &value) != NV_OK ||
            value != *e->data)
            return 0;
        ++count;
    }

    // Check the actual case-insensitive lookup, absent and invalid keys.
    // The vendor debug-level sentinel means no explicit override.
    if (!count || !neko_nv_registry_native_count_is(count) ||
        RmReadRegistryDword(NULL, "resmandebuglevel", &value) != NV_OK ||
        value != (NvU32)~0u)
        return 0;
    value = 0x12345678u;
    return RmReadRegistryDword(NULL, "NekotiaAbsentRegistryEntry", &value) != NV_OK &&
           value == 0x12345678u &&
           RmReadRegistryDword(NULL, NULL, &value) == NV_ERR_INVALID_ARGUMENT &&
           RmReadRegistryDword(NULL, NV_REG_RESMAN_DEBUG_LEVEL, NULL) == NV_ERR_INVALID_ARGUMENT;
}

NV_STATUS NV_API_CALL os_registry_init(void)
{
    // Only the actual fresh RmInitRegistry owner may seed the global list.
    // Failure cleanup is now owned by that genuine upstream constructor,
    // never by a second adapter owner/adoption of a pre-existing registry.
    if (!portIsInitialized() || !neko_nv_can_sleep() ||
        !neko_nv_registry_native_seed_allowed())
        return NV_ERR_INVALID_STATE;
    // Like the original Linux provider, seed actual nv_parms[] through the
    // upstream writer. The optional string defaults are NULL; no overrides.
    for (const nv_parm_t *e = nv_parms; e->name; ++e) {
        NV_STATUS status = osWriteRegistryDword(NULL, e->name, *e->data);
        if (status != NV_OK)
            return status;
    }
    return check_defaults() ? NV_OK : NV_ERR_INVALID_STATE;
}

int neko_nv_registry_check(void)
{
    return staged_generation && staged_generation == neko_nv_registry_native_generation() &&
           portIsInitialized() && check_defaults();
}

int neko_nv_registry_boot_clean(void)
{
    // No stage receipt, actual global generation/list, partial construction,
    // outstanding private one-shot, or unverified allocator balance remains.
    return !staged_generation && !fixture_unverified &&
        !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
        neko_nv_registry_native_idle();
}

int neko_nv_registry_start(void)
{
    if (!neko_nv_registry_boot_clean() || !portIsInitialized() || !neko_nv_can_sleep())
        return 0;
    if (RmInitRegistry() != NV_OK)
        return 0;
    // Claim only the actual newly constructed generation.
    staged_generation = neko_nv_registry_native_generation();
    if (neko_nv_registry_check())
        return 1;
    if (staged_generation && staged_generation == neko_nv_registry_native_generation())
        (void)neko_nv_registry_stop();
    return 0;
}

int neko_nv_registry_stop(void)
{
    // A stale stage receipt must not destroy a later actual vendor owner.
    if (!staged_generation || staged_generation != neko_nv_registry_native_generation() ||
        !portIsInitialized() || !neko_nv_can_sleep())
        return 0;
    if (RmDestroyRegistry(NULL) != NV_OK || !neko_nv_registry_native_idle())
        return 0;
    staged_generation = 0;
    // Verify actual key removal as well as the real empty head/generation.
    NvU32 value;
    for (const nv_parm_t *e = nv_parms; e->name; ++e)
        if (RmReadRegistryDword(NULL, e->name, &value) == NV_OK)
            return 0;
    return 1;
}

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats) || !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetTotalStats)
#error "native registry fixture requires actual NVPort active and cumulative allocation counters"
#endif
static int allocation_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetActiveStats(NULL, out) == NV_OK;
}

static int same_stats(const PORT_MEM_TRACK_ALLOCATOR_STATS *a,
                      const PORT_MEM_TRACK_ALLOCATOR_STATS *b)
{
    return a->numAllocations == b->numAllocations && a->allocatedSize == b->allocatedSize &&
           a->usefulSize == b->usefulSize && a->metaSize == b->metaSize;
}

static int same_allocations(const PORT_MEM_TRACK_ALLOCATOR_STATS *before)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS now;
    return allocation_snapshot(&now) && same_stats(&now, before);
}

static int total_snapshot(PORT_MEM_TRACK_ALLOCATOR_STATS *out)
{
    return portMemExTrackingGetTotalStats(NULL, out) == NV_OK;
}

static int real_allocations_grew(const PORT_MEM_TRACK_ALLOCATOR_STATS *before,
                                const PORT_MEM_TRACK_ALLOCATOR_STATS *live,
                                const PORT_MEM_TRACK_ALLOCATOR_STATS *total_before,
                                const PORT_MEM_TRACK_ALLOCATOR_STATS *total_live)
{
    // Every new actual default owns a node and a copied name. This native
    // vendor release profile does not track active byte sizes without
    // allocation metadata. Count the real live owners and check genuinely
    // available cumulative requested bytes; never claim unsupported bytes.
    const NvU32 min_allocs = default_count() * 2;
    if (live->numAllocations < before->numAllocations ||
        live->numAllocations - before->numAllocations < min_allocs ||
        total_live->numAllocations < total_before->numAllocations ||
        total_live->numAllocations - total_before->numAllocations < min_allocs ||
        total_live->usefulSize <= total_before->usefulSize ||
        total_live->allocatedSize <= total_before->allocatedSize)
        return 0;
#if PORT_MEM_TRACK_ALLOC_SIZE
    return live->usefulSize > before->usefulSize && live->allocatedSize > before->allocatedSize;
#else
    return !before->usefulSize && !live->usefulSize &&
           !before->allocatedSize && !live->allocatedSize &&
           !before->metaSize && !live->metaSize;
#endif
}

static int verified_cold(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline)
{
    return neko_nv_registry_boot_clean() && same_allocations(baseline);
}

// Test direct vendor owner independent of the native probe receipt. Verify
// duplicate direct/probe requests cannot touch that owner or its allocations.
static int direct_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, uint64_t *last)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS total_before;
    if (!verified_cold(baseline) || !total_snapshot(&total_before) ||
        RmInitRegistry() != NV_OK)
        return 0;
    uint64_t generation = neko_nv_registry_native_generation();
    if (!generation)
        return 0; // unknown actual registry owner; do not guess a release
    PORT_MEM_TRACK_ALLOCATOR_STATS live, total_live, total_after;
    int ok = (!*last || generation == *last + 1) && check_defaults() &&
        allocation_snapshot(&live) && total_snapshot(&total_live) &&
        real_allocations_grew(baseline, &live, &total_before, &total_live);
    if (ok)
        ok = !neko_nv_registry_check() && !neko_nv_registry_start() &&
            !neko_nv_registry_stop() && RmInitRegistry() == NV_ERR_STATE_IN_USE &&
            neko_nv_registry_native_generation() == generation && check_defaults() &&
            same_allocations(&live) && total_snapshot(&total_after) &&
            same_stats(&total_live, &total_after);
    if (neko_nv_registry_native_generation() != generation ||
        RmDestroyRegistry(NULL) != NV_OK)
        return 0;
    *last = generation;
    return ok && verified_cold(baseline);
}

static int staged_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline, uint64_t *last)
{
    if (!verified_cold(baseline) || !neko_nv_registry_start())
        return 0;
    uint64_t generation = neko_nv_registry_native_generation();
    PORT_MEM_TRACK_ALLOCATOR_STATS live;
    int ok = generation && generation == *last + 1 && neko_nv_registry_check() &&
        allocation_snapshot(&live) && !neko_nv_registry_start() &&
        RmInitRegistry() == NV_ERR_STATE_IN_USE &&
        neko_nv_registry_native_generation() == generation && same_allocations(&live);
    if (!neko_nv_registry_stop())
        return 0;
    *last = generation;
    return ok && !neko_nv_registry_stop() && verified_cold(baseline);
}

static int failed_cycle(const PORT_MEM_TRACK_ALLOCATOR_STATS *baseline,
                        uint32_t site, uint32_t ordinal)
{
    if (!verified_cold(baseline) || !neko_nv_init_fixture_allowed() || !neko_nv_can_sleep())
        return 0;
    uint64_t owner = neko_nv_thread();
    if (!owner)
        return 0;
    fault_site = site;
    fault_ordinal = ordinal;
    fault_seen = fault_hits = 0;
    __atomic_store_n(&fault_thread, owner, __ATOMIC_RELEASE);
    NV_STATUS result = RmInitRegistry();
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    int hit = fault_hits == 1;
    fault_site = fault_ordinal = fault_seen = fault_hits = 0;

    // For these two exact vendor allocation failures the actual writer
    // returns NV_ERR_GENERIC. It must have retired the entire partial list.
    if (result == NV_OK && neko_nv_registry_native_generation()) {
        // Unexpected successful injection: retire the known fresh owner
        // before failing the fixture. Never claim this was a failed alloc.
        (void)RmDestroyRegistry(NULL);
    }
    return result == NV_ERR_GENERIC && hit && verified_cold(baseline);
}

int neko_nv_registry_boot_check(void)
{
    if (!neko_nv_registry_boot_clean() || !neko_nv_can_sleep() ||
        !neko_nv_init_fixture_allowed() || !neko_nv_early_assertions_clear())
        return 0;
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!allocation_snapshot(&baseline))
        return 0;
    const uint32_t count = default_count();
    if (count < 3 || count > 1024)
        return 0;
    uint64_t last = 0;
    const uint32_t ordinals[] = {0, count / 2, count - 1};
    const uint32_t sites[] = {NEKO_NV_REGISTRY_ALLOC_NODE, NEKO_NV_REGISTRY_ALLOC_NAME};
    int ok = direct_cycle(&baseline, &last);
    uint32_t cases = 0;
    for (unsigned s = 0; ok && s < NV_ARRAY_ELEMENTS(sites); ++s)
        for (unsigned i = 0; ok && i < NV_ARRAY_ELEMENTS(ordinals); ++i) {
            ok = failed_cycle(&baseline, sites[s], ordinals[i]) &&
                // Restart the actual constructor and prove failures didn't
                // consume a generation. Check the entire real default list.
                direct_cycle(&baseline, &last);
            if (ok) ++cases;
        }
    if (ok)
        ok = staged_cycle(&baseline, &last) && direct_cycle(&baseline, &last);
    if (!verified_cold(&baseline))
        fixture_unverified = NV_TRUE;
    ok &= !fixture_unverified && cases == 6 && neko_nv_early_assertions_clear();
    if (ok)
        neko_nv_log("[nvidia] actual pinned global registry node/name allocation failures, duplicate owner denial, rollback and restart passed (cases 6); no OBJSYS\n");
    return ok;
}
