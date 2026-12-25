// A real, independently reachable RM startup stage: allocate the upstream
// thread-state database and exercise the TLS implementation used by RM.
#include "core/core.h"
#include "core/system.h"
#include "core/thread_state.h"
#include "tls/tls.h"
#include "os-interface.h"
#include "rm_start.h"
#include "bridge.h"
#include "port.h"
#include "native_init_patch.h"
#include "platform_os.h"
#include "log.h"
#include "nvlog/nvlog.h"

extern THREAD_STATE_DB threadStateDatabase;
static NvBool started;
static NvU64 check_id;
static PORT_ATOMIC NvU32 assertion_count;

// Before OBJSYS/RCDB exist, the assertion hook needs a native early journal.
// Preserve reporting and fail the startup diagnostic after any assertion; no
// attempt is made to pretend to probe GPUs or initialize the unavailable RCDB.
static void early_assert(NvU32 status, NvU32 line, NvU64 ip)
{
    portAtomicIncrementU32(&assertion_count);
    neko_nv_log("[nvidia] early RM assertion: line ");
    neko_nv_log_number(line);
    neko_nv_log(" status ");
    neko_nv_log_number(status);
    neko_nv_log("\n");
    // The raw kernel return address is deliberately not exported from this ABI.
    (void)ip;
}
void neko_nv_early_rcdb_assert(NvU32 line, NvU64 ip) { early_assert(0, line, ip); }
void neko_nv_early_rcdb_assert_status(NvU32 status, NvU32 line, NvU64 ip)
{
    early_assert(status, line, ip);
}
// Read the genuine early journal latch for private prepublication fixtures.
// Never clear, suppress or fabricate an assertion result.
int neko_nv_early_assertions_clear(void)
{
    return __atomic_load_n(&assertion_count, __ATOMIC_ACQUIRE) == 0;
}

NvBool NV_API_CALL os_is_isr(void)
{
    return neko_nv_in_irq() != 0;
}

int neko_nv_thread_state_start(void)
{
    // The staged ordinary probe acquires its DB before NvLog, owning the
    // first real TLS reference. The independent root-only fixtures use
    // threadStateGlobalAlloc directly with their own known reference count.
    if (!neko_nv_probe_prepublication_owner_context() || SYS_GET_INSTANCE() || started || !portIsInitialized() ||
        assertion_count || !neko_nv_thread_native_idle() || !neko_nv_tls_native_idle() ||
        !neko_nv_log_vendor_absent() || neko_nv_port_native_refs() != 1)
        return 0;

    // The version-pinned native derivative owns its real TLS reference
    // and actual DB allocations, and propagates/rolls back failures itself.
    if (threadStateGlobalAlloc() != NV_OK)
    {
        if (!neko_nv_thread_native_idle() || !neko_nv_tls_native_idle() ||
            neko_nv_port_native_refs() != 1)
            neko_nv_bugcheck(NV_ERR_INVALID_STATE);
        return 0;
    }

    started = NV_TRUE;
    check_id = tlsEntryAlloc();
    if (!check_id || check_id == (NvU64)TLS_ERROR_VAL || assertion_count ||
        !neko_nv_thread_native_ready() || !neko_nv_tls_native_ready())
    {
        neko_nv_thread_state_stop();
        return 0;
    }
    return 1;
}

void neko_nv_thread_state_stop(void)
{
    if (!neko_nv_probe_prepublication_owner_context() || !started)
        return;
    // The staged DB is the last TLS owner, including the real constructor
    // success followed by check_id failure. A logical slot ID is not proof
    // of a live entry or a prerequisite of clean rollback. Check actual
    // emptiness before the original destructors clear the structures.
    if (!neko_nv_log_vendor_absent() || !neko_nv_thread_probe_entries_empty() ||
        !neko_nv_tls_probe_entries_empty(1) || neko_nv_port_native_refs() != 2)
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    threadStateGlobalFree(); // actual DB owns/releases exactly its real TLS ref
    if (!neko_nv_probe_prepublication_owner_context() || !neko_nv_thread_native_idle() ||
        !neko_nv_tls_native_idle() || neko_nv_port_native_refs() != 1)
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    started = NV_FALSE;
    check_id = 0;
}

// Only the prepublication integration fixture can arm an exact one-shot
// allocation-site failure. Nothing in the global allocator is overridden.
// A different thread, IRQ, site or ordinal cannot consume this test fault.
static NvU64 fault_thread;
static NvU32 fault_site, fault_ordinal, fault_hits;
static NvBool faults_verified;
static NvU32 verified_cases;
static NvBool log_faults_verified;
static NvU32 log_verified_cases;

int neko_nv_init_alloc_fault(uint32_t site, uint32_t ordinal)
{
    NvU64 owner = __atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE);
    if (!owner || owner != neko_nv_thread() || os_is_isr() ||
        site != fault_site || ordinal != fault_ordinal || fault_hits)
        return 0;
    ++fault_hits;
    return 1;
}

static int arm_fault(NvU32 site, NvU32 ordinal)
{
    if (__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) || started ||
        !neko_nv_init_fixture_allowed() || !neko_nv_can_sleep())
        return 0;
    NvU64 thread = neko_nv_thread();
    if (!thread) return 0;
    fault_site = site;
    fault_ordinal = ordinal;
    fault_hits = 0;
    __atomic_store_n(&fault_thread, thread, __ATOMIC_RELEASE);
    return 1;
}

static int disarm_fault(void)
{
    __atomic_store_n(&fault_thread, 0, __ATOMIC_RELEASE);
    int hit = fault_hits == 1;
    fault_site = fault_ordinal = fault_hits = 0;
    return hit;
}

static int tls_live_refs(NvU32 expected)
{
    return neko_nv_tls_native_refs() == expected &&
           (expected ? neko_nv_tls_native_ready() : neko_nv_tls_native_idle());
}

#if !PORT_IS_FUNC_SUPPORTED(portMemExTrackingGetActiveStats)
#error "native TLS failure fixture requires genuine vendor active allocation counters"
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

static int check_actual_tls_slot(void)
{
    NvU64 id = tlsEntryAlloc();
    if (!id || id == (NvU64)TLS_ERROR_VAL) return 0;
    char token;
    NvP64 *entry = tlsEntryAcquire(id);
    if (!entry) return 0;
    int ok = *entry == NvP64_NULL;
    *entry = &token;
    ok &= tlsEntryGet(id) == &token;
    ok &= tlsEntryRelease(id) == 0 && tlsEntryGet(id) == NvP64_NULL;
    return ok;
}

static int check_tls_failure(NvU32 site, NV_STATUS expected)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !allocation_snapshot(&baseline) || !arm_fault(site, 0))
        return 0;
    NV_STATUS status = tlsInitialize();
    int hit = disarm_fault();
    if (status != expected || !hit || !neko_nv_tls_native_idle() || !same_allocations(&baseline))
    {
        // If injection missed and the actual library successfully owns a
        // single well-formed ref, release that ref. Never destroy an
        // unverified partial object or attempt to mask an invariant failure.
        if (status == NV_OK && tls_live_refs(1)) tlsShutdown();
        return 0;
    }
    if (tlsInitialize() != NV_OK || !tls_live_refs(1))
        return 0;
    int ok = check_actual_tls_slot();
    tlsShutdown();
    return ok && neko_nv_tls_native_idle() && neko_nv_thread_native_idle() &&
           same_allocations(&baseline);
}

static int try_real_db_cycle(NvU32 existing_tls, NvU32 *cpu_count)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!tls_live_refs(existing_tls) || !neko_nv_thread_native_idle() ||
        !allocation_snapshot(&baseline) || threadStateGlobalAlloc() != NV_OK)
        return 0;
    if (!neko_nv_thread_native_ready() || !tls_live_refs(existing_tls + 1))
        return 0; // uncertain ownership: do not blindly destroy
    NvU32 n = threadStateDatabase.maxCPUs;
    int ok = n >= 32 && n <= 256;
    for (NvU32 i = 0; ok && i < n; ++i)
        ok &= threadStateDatabase.pIsrlocklessThreadNode[i].ppIsrThreadStateGpu != NULL;
    if (cpu_count && ok) *cpu_count = n;
    // A duplicate request must not overwrite the actual singleton or take
    // another TLS ref. The real allocation remains intact for its owner.
    ok &= threadStateGlobalAlloc() == NV_ERR_STATE_IN_USE &&
          neko_nv_thread_native_ready() && tls_live_refs(existing_tls + 1);
    threadStateGlobalFree();
    ok &= neko_nv_thread_native_idle() && tls_live_refs(existing_tls);
    threadStateGlobalFree(); // now no owned object/ref; must be harmless
    return ok && neko_nv_thread_native_idle() && tls_live_refs(existing_tls) &&
           same_allocations(&baseline);
}

static int check_db_failure(NvU32 site, NvU32 ordinal, NV_STATUS expected,
                           NvBool external_tls)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline, owner;
    if (!neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !allocation_snapshot(&baseline)) return 0;
    const NvU32 existing = external_tls ? 1 : 0;
    if (external_tls && (tlsInitialize() != NV_OK || !tls_live_refs(1))) return 0;
    if (!allocation_snapshot(&owner) || !arm_fault(site, ordinal))
    {
        if (external_tls) tlsShutdown();
        return 0;
    }

    NV_STATUS status = threadStateGlobalAlloc();
    int hit = disarm_fault();
    int ok = status == expected && hit && neko_nv_thread_native_idle() &&
             tls_live_refs(existing) && same_allocations(&owner);
    if (!ok)
    {
        // Unexpected success owns actual initialized resources; only free
        // with genuine complete state and exact ref ownership observed.
        if (status == NV_OK && neko_nv_thread_native_ready() && tls_live_refs(existing + 1))
            threadStateGlobalFree();
        if (external_tls && neko_nv_thread_native_idle() && tls_live_refs(1))
            tlsShutdown();
        return 0;
    }

    threadStateGlobalFree(); // exact failed-init rollback must not consume external TLS
    ok = neko_nv_thread_native_idle() && tls_live_refs(existing) &&
         same_allocations(&owner) && try_real_db_cycle(existing, NULL);
    if (external_tls && neko_nv_thread_native_idle() && tls_live_refs(1))
        tlsShutdown(); // independent fixture owner only
    return ok && neko_nv_thread_native_idle() && neko_nv_tls_native_idle() &&
           same_allocations(&baseline);
}

// Real cold TLS owner and actual live monotonic IDs; the boundary denial is
// checked with an isolated counter inside the same pinned derivative helper,
// never by altering a live global counter. The existing allocation-failure
// case count remains exact and separate.
static int check_tls_id_bound(void)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    if (!neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !allocation_snapshot(&baseline) || tlsInitialize() != NV_OK)
        return 0;
    if (!tls_live_refs(1))
        return 0; // unverified native ownership
    int ok = neko_nv_tls_native_id_boundary_check();
    NvU64 first = tlsEntryAlloc();
    NvU64 second = tlsEntryAlloc();
    ok &= first == (NvU64)TLS_ENTRY_ID_DYNAMIC + 1 &&
          second == first + 1 && second < TLS_ENTRY_ID_TAG_START &&
          check_actual_tls_slot();
    tlsShutdown();
    return ok && !assertion_count && neko_nv_tls_native_idle() &&
        neko_nv_thread_native_idle() && same_allocations(&baseline);
}

int neko_nv_thread_init_failure_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() || started ||
        !portIsInitialized() || assertion_count ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle())
        return 0;
    faults_verified = NV_FALSE;
    verified_cases = 0;

    // Measure the actual number of per-CPU allocations from a real cold
    // successful constructor. No synthetic CPU topology or fake OBJSYS.
    NvU32 cpus = 0;
    if (!try_real_db_cycle(0, &cpus) || !cpus) return 0;

    if (!check_tls_failure(NEKO_NV_INIT_TLS_ALLOCATOR, NV_ERR_NO_MEMORY)) return 0;
    ++verified_cases;
    if (!check_tls_failure(NEKO_NV_INIT_TLS_PASSIVE_LOCK, NV_ERR_INSUFFICIENT_RESOURCES)) return 0;
    ++verified_cases;
    if (!check_tls_failure(NEKO_NV_INIT_TLS_ISR_LOCK, NV_ERR_INSUFFICIENT_RESOURCES)) return 0;
    ++verified_cases;

    // Propagate the real TLS failure from the global constructor itself;
    // no external owner, then fail its own lock allocation with cold TLS.
    if (!check_db_failure(NEKO_NV_INIT_TLS_ISR_LOCK, 0, NV_ERR_INSUFFICIENT_RESOURCES, NV_FALSE)) return 0;
    ++verified_cases;
    if (!check_db_failure(NEKO_NV_INIT_THREAD_SPIN, 0, NV_ERR_INSUFFICIENT_RESOURCES, NV_FALSE)) return 0;
    ++verified_cases;
    // The remaining failures exercise unwinding while a separately held
    // real TLS reference must survive both failure and repeated GlobalFree.
    if (!check_db_failure(NEKO_NV_INIT_THREAD_DEFERRED, 0, NV_ERR_NO_MEMORY, NV_TRUE)) return 0;
    ++verified_cases;
    if (!check_db_failure(NEKO_NV_INIT_THREAD_CPU_ARRAY, 0, NV_ERR_NO_MEMORY, NV_TRUE)) return 0;
    ++verified_cases;
    for (NvU32 i = 0; i < cpus; ++i)
    {
        if (!check_db_failure(NEKO_NV_INIT_THREAD_CPU_NODE, i, NV_ERR_NO_MEMORY, NV_TRUE)) return 0;
        ++verified_cases;
    }
    if (!check_tls_id_bound()) return 0;
    neko_nv_log("[nvidia] actual TLS dynamic ID namespace bound and repeated exhaustion verified; live IDs remain monotonic\n");
    faults_verified = !assertion_count && neko_nv_tls_native_idle() &&
                      neko_nv_thread_native_idle() && portIsInitialized() &&
                      verified_cases == cpus + 7;
    if (faults_verified)
    {
        neko_nv_log("[nvidia] actual pinned TLS/thread-state allocation failures, rollback and restart passed (cases ");
        neko_nv_log_number(verified_cases);
        neko_nv_log("); no OBJSYS\n");
    }
    return faults_verified;
}


// Genuine independent vendor NvLog/DBG allocation-failure lifecycle. The
// sink and root already exist, but no DB, global vendor logger or user file
// is published. Each injected failure is local to its actual call site.
static int try_real_log_cycle(NvU32 existing)
{
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline;
    // A cold first TLS owner takes one real Port ref. The logger takes
    // its own and DBG another; shared existing TLS does not acquire a new
    // Port ref. This isolated root-only fixture starts with base(+TLS).
    const NvU32 before = 1 + (existing ? 1 : 0);
    const NvU32 live = before + 2 + (existing ? 0 : 1);
    if (existing > 1 || neko_nv_port_native_refs() != before ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_thread_native_idle() || !tls_live_refs(existing) ||
        !allocation_snapshot(&baseline) || neko_nv_log_vendor_start_status() != NV_OK)
        return 0;
    if (!neko_nv_log_vendor_state_check() || !tls_live_refs(existing + 1))
        return 0; // ownership failed validation, never blindly destroy
    int ok = neko_nv_port_native_refs() == live &&
             neko_nv_log_vendor_ref_check() && neko_nv_log_check() &&
             neko_nv_log_vendor_start_status() == NV_ERR_INVALID_STATE &&
             !neko_nv_log_vendor_start() && neko_nv_port_native_refs() == live &&
             !assertion_count;
    ok &= neko_nv_log_vendor_stop() && neko_nv_log_vendor_absent() &&
          neko_nv_nvlog_native_idle() && tls_live_refs(existing) &&
          neko_nv_thread_native_idle() && same_allocations(&baseline) &&
          neko_nv_port_native_refs() == before;
    return ok;
}

static int check_log_failure(NvU32 site, NvBool external_tls)
{
    // Exact status of the pinned native constructors at each scoped refusal.
    // TLS failure propagates through nvlogInit; DBG is the actual bool ABI.
    const NV_STATUS expected = site == NEKO_NV_INIT_TLS_ALLOCATOR ? NV_ERR_NO_MEMORY :
        (site == NEKO_NV_INIT_DBG_LOCK ? NV_ERR_GENERIC : NV_ERR_INSUFFICIENT_RESOURCES);
    PORT_MEM_TRACK_ALLOCATOR_STATS baseline, owner;
    if (!neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() ||
        !neko_nv_log_vendor_absent() || neko_nv_port_native_refs() != 1 ||
        !allocation_snapshot(&baseline)) return 0;
    const NvU32 existing = external_tls ? 1 : 0;
    const NvU32 owner_port_refs = 1 + existing;
    if (external_tls && (tlsInitialize() != NV_OK || !tls_live_refs(1))) return 0;
    if (neko_nv_port_native_refs() != owner_port_refs ||
        !allocation_snapshot(&owner) || !arm_fault(site, 0))
    {
        if (external_tls) tlsShutdown();
        return 0;
    }
    NV_STATUS status = neko_nv_log_vendor_start_status();
    int acquired = status == NV_OK;
    int hit = disarm_fault();
    int ok = status == expected && hit && neko_nv_log_vendor_absent() &&
             neko_nv_nvlog_native_idle() && tls_live_refs(existing) &&
             neko_nv_thread_native_idle() && same_allocations(&owner) &&
             neko_nv_port_native_refs() == owner_port_refs;
    if (!ok)
    {
        if (acquired && neko_nv_log_vendor_state_check() && tls_live_refs(existing + 1))
            (void)neko_nv_log_vendor_stop();
        if (external_tls && neko_nv_log_vendor_absent() && tls_live_refs(1))
            tlsShutdown();
        return 0;
    }
    // A failed first acquire owns neither destructor; prove actual
    // repeated vendor cleanup leaves independent TLS/port ownership.
    NV_STATUS destroy_status = nvlogDestroy();
    DBG_DESTROY();
    ok &= destroy_status == NV_OK && !neko_nv_log_vendor_stop() &&
          neko_nv_log_vendor_absent() && tls_live_refs(existing) &&
          same_allocations(&owner) && neko_nv_port_native_refs() == owner_port_refs &&
          try_real_log_cycle(existing);
    if (external_tls && neko_nv_log_vendor_absent() && tls_live_refs(1))
        tlsShutdown();
    return ok && neko_nv_log_vendor_absent() && neko_nv_thread_native_idle() &&
           neko_nv_tls_native_idle() && same_allocations(&baseline) &&
           !assertion_count && portIsInitialized() && neko_nv_port_native_refs() == 1;
}

int neko_nv_log_init_failure_check(void)
{
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() || started ||
        !neko_nv_log_sink_check() || !neko_nv_log_vendor_absent() ||
        !neko_nv_tls_native_idle() || !neko_nv_thread_native_idle() || assertion_count)
        return 0;
    log_faults_verified = NV_FALSE;
    log_verified_cases = 0;
    const NvU32 cold[] = {
        NEKO_NV_INIT_NVLOG_MAIN, NEKO_NV_INIT_NVLOG_BUFFERS, NEKO_NV_INIT_NVLOG_FLUSH,
        NEKO_NV_INIT_TLS_ALLOCATOR, NEKO_NV_INIT_TLS_PASSIVE_LOCK, NEKO_NV_INIT_TLS_ISR_LOCK,
        NEKO_NV_INIT_DBG_LOCK
    };
    const NvU32 external[] = {
        NEKO_NV_INIT_NVLOG_MAIN, NEKO_NV_INIT_NVLOG_BUFFERS, NEKO_NV_INIT_NVLOG_FLUSH,
        NEKO_NV_INIT_DBG_LOCK
    };
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(cold); ++i)
    {
        if (!check_log_failure(cold[i], NV_FALSE)) return 0;
        ++log_verified_cases;
    }
    for (NvU32 i = 0; i < NV_ARRAY_ELEMENTS(external); ++i)
    {
        if (!check_log_failure(external[i], NV_TRUE)) return 0;
        ++log_verified_cases;
    }
    log_faults_verified = neko_nv_log_vendor_absent() && neko_nv_tls_native_idle() &&
        neko_nv_thread_native_idle() && neko_nv_port_native_refs() == 1 && !assertion_count &&
        log_verified_cases == NV_ARRAY_ELEMENTS(cold) + NV_ARRAY_ELEMENTS(external);
    if (log_faults_verified)
    {
        neko_nv_log("[nvidia] actual native log startup status propagated through eleven scoped allocation refusals; no OBJSYS\n");
        neko_nv_log("[nvidia] actual NVPort TLS, NvLog and DBG reference counts verified through rollback and retirement to base ref 1; no OBJSYS\n");
        neko_nv_log("[nvidia] actual pinned NvLog/DBG allocation failures, rollback and restart passed (cases ");
        neko_nv_log_number(log_verified_cases);
        neko_nv_log("); no OBJSYS\n");
    }
    return log_faults_verified;
}

int neko_nv_log_init_failure_status(void)
{
    return log_faults_verified && log_verified_cases == 11 && started &&
           !assertion_count && !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           neko_nv_log_vendor_state_check() && neko_nv_thread_native_ready() &&
           neko_nv_tls_native_ready();
}

int neko_nv_thread_init_failure_status(void)
{
    return faults_verified && verified_cases >= 39 && started && !assertion_count &&
           !__atomic_load_n(&fault_thread, __ATOMIC_ACQUIRE) &&
           neko_nv_thread_native_ready() && neko_nv_tls_native_ready();
}

int neko_nv_thread_state_check(void)
{
    if (!started || assertion_count || os_is_isr() || !os_semaphore_may_sleep() ||
        !neko_nv_thread_native_ready() || !neko_nv_tls_native_ready() ||
        !threadStateDatabase.spinlock ||
        !threadStateDatabase.ppISRDeferredIntHandlerThreadNode ||
        !threadStateDatabase.pIsrlocklessThreadNode ||
        !threadStateDatabase.maxCPUs)
        return 0;
    for (NvU32 i = 0; i < threadStateDatabase.maxCPUs; ++i)
        if (!threadStateDatabase.pIsrlocklessThreadNode[i].ppIsrThreadStateGpu)
            return 0;

    // Exercise the actual upstream map, allocator and refcounting in the
    // calling thread. No GPU or unverified firmware is needed.
    char token_a, token_b;
    NvP64 first = &token_a, second = &token_b;
    NvP64 *entry = tlsEntryAcquire(check_id);
    if (!entry)
        return 0;

    int ok = *entry == NvP64_NULL;
    *entry = first;
    NvP64 *same = tlsEntryAcquire(check_id);
    if (same)
    {
        ok &= same == entry && *same == first && tlsEntryGet(check_id) == first;
        ok &= tlsEntrySet(check_id, second) && *entry == second;
        ok &= tlsEntryRelease(check_id) == 1;
    }
    else
        ok = 0;
    ok &= tlsEntryRelease(check_id) == 0;
    ok &= tlsEntryGet(check_id) == NvP64_NULL;
    return ok && !assertion_count;
}
