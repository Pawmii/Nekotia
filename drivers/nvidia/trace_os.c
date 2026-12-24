// Native redacted best-effort operational trace transport for 620.73.04.
// Unlike event data delivery to an RM file, these tracepoints are advisory:
// pinned nv-report-gpu-op-event.c returns NV_OK for the five valid levels even
// when no Linux trace subscriber is enabled. Loss here is explicitly counted.
// nv_post_event is deliberately separate and unresolved: it requires a held
// authorized nv_file_private_t, a per-open event queue, posting references,
// and a poll/wakeup lifecycle (see rm_file_os.md). This sink is not that queue.
#include <nv.h>
#include <events/gpu/gpu_event_defs.h>
#include "bridge.h"
#include "trace_os.h"

_Static_assert(sizeof(struct NekoNvTraceRecord) == 10, "redacted record ABI");
_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0), "trace admission must be lock-free");
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0), "trace loss counter must be lock-free");

struct TraceRing {
    uint32_t lock;
    uint32_t oldest;
    uint32_t retained;
    uint32_t accepted_by_level[NEKO_NV_TRACE_LEVELS];
    uint32_t overwritten;
    uint32_t dropped_metadata;
    // A wider internal counter makes racing increments at the public 32-bit
    // saturation threshold harmless: at most already-admitted increments
    // overshoot it. Later producers stop incrementing. Readers clamp it.
    uint64_t dropped_contention;
    struct NekoNvTraceRecord records[NEKO_NV_TRACE_CAPACITY];
};

// Static module lifetime. Future full RM teardown must quiesce its real
// producers before unloading their callback code/storage. No unload or GPU
// attachment is implemented by this transport.
static struct TraceRing operational_trace;

static int try_lock(struct TraceRing *ring)
{
    uint32_t clear = 0;
    return __atomic_compare_exchange_n(&ring->lock, &clear, 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void unlock(struct TraceRing *ring)
{
    __atomic_store_n(&ring->lock, 0, __ATOMIC_RELEASE);
}

static void count_one(uint32_t *counter)
{
    if (*counter != NEKO_NV_TRACE_COUNT_MAX)
        ++*counter;
}

static void count_contention(struct TraceRing *ring)
{
    // One load and at most one locked increment. No lock retry or spin,
    // including interruption of the ring's current producer/consumer.
    if (__atomic_load_n(&ring->dropped_contention, __ATOMIC_RELAXED) < NEKO_NV_TRACE_COUNT_MAX)
        (void)__atomic_fetch_add(&ring->dropped_contention, 1, __ATOMIC_RELAXED);
}

static uint32_t contention_count(const struct TraceRing *ring)
{
    uint64_t count = __atomic_load_n(&ring->dropped_contention, __ATOMIC_RELAXED);
    return count >= NEKO_NV_TRACE_COUNT_MAX ? NEKO_NV_TRACE_COUNT_MAX : (uint32_t)count;
}

static int level_index(NvU8 level)
{
    switch (level) {
        case GPU_OPERATIONAL_EVENT_LOG_LEVEL_TELEMETRY:  return 0;
        case GPU_OPERATIONAL_EVENT_LOG_LEVEL_DIAGNOSTIC: return 1;
        case GPU_OPERATIONAL_EVENT_LOG_LEVEL_NOTICE:     return 2;
        case GPU_OPERATIONAL_EVENT_LOG_LEVEL_WARNING:    return 3;
        case GPU_OPERATIONAL_EVENT_LOG_LEVEL_ERROR:      return 4;
        default: return -1;
    }
}

static int metadata_valid(const nv_gpu_op_event_t *event)
{
    NvU16 category = event->category;
    if (!((category >= GPU_OPERATIONAL_EVENT_CATEGORY_TIMEOUT &&
           category <= GPU_OPERATIONAL_EVENT_CATEGORY_TRANSLATION_FAULT) ||
          category == GPU_OPERATIONAL_EVENT_CATEGORY_UNCLASSIFIED_ERROR ||
          (category >= GPU_OPERATIONAL_EVENT_CATEGORY_INITIALIZATION &&
           category <= GPU_OPERATIONAL_EVENT_CATEGORY_RESOURCE_THRESHOLD) ||
          category == GPU_OPERATIONAL_EVENT_CATEGORY_TELEMETRY ||
          category == GPU_OPERATIONAL_EVENT_CATEGORY_DEBUG))
        return 0;

    switch (event->severity) {
        case OPERATIONAL_EVENT_SEVERITY_INFORMATIONAL:
        case OPERATIONAL_EVENT_SEVERITY_CORRECTED:
        case OPERATIONAL_EVENT_SEVERITY_RECOVERABLE:
        case OPERATIONAL_EVENT_SEVERITY_FATAL: break;
        default: return 0;
    }

    return event->scope <= GPU_OPERATIONAL_EVENT_SCOPE_ENGINE &&
           (event->originator == GPU_OPERATIONAL_EVENT_ORIGINATOR_NONE ||
           (event->originator >= GPU_OPERATIONAL_EVENT_ORIGINATOR_PF_GSP_FW &&
            event->originator <= GPU_OPERATIONAL_EVENT_ORIGINATOR_VF_DRIVER));
}

static NV_STATUS emit(struct TraceRing *ring, const nv_gpu_op_event_t *event)
{
    // The pinned path takes a live immutable kernel event for this call.
    // Never expose this as a raw pointer input to a user-facing control API.
    if (event == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    int level = level_index(event->log_level);
    if (level < 0)
        return NV_ERR_INVALID_ARGUMENT;

    if (!try_lock(ring)) {
        count_contention(ring);
        return NV_OK;
    }
    if (!metadata_valid(event)) {
        // Unsupported/unrecognized category/severity/scope/originator:
        // keep Linux's valid-level success contract, but no raw metadata.
        count_one(&ring->dropped_metadata);
        unlock(ring);
        return NV_OK;
    }

    // Explicit field selection, never copy the input struct or padding.
    // Event code is module-defined and not restricted to GPU_OP_EVENT_CODE.
    struct NekoNvTraceRecord record = {
        .category = event->category,
        .event_code = event->event_code,
        .severity = event->severity,
        .scope = event->scope,
        .originator = event->originator,
        .log_level = event->log_level,
        .simulated = (event->group_attributes & OPERATIONAL_EVENT_GROUP_ATTR_SIMULATED_TRUE) != 0,
        .reserved = 0
    };
    uint32_t tail = (ring->oldest + ring->retained) % NEKO_NV_TRACE_CAPACITY;
    ring->records[tail] = record;
    count_one(&ring->accepted_by_level[level]);
    if (ring->retained == NEKO_NV_TRACE_CAPACITY) {
        ring->oldest = (ring->oldest + 1u) % NEKO_NV_TRACE_CAPACITY;
        count_one(&ring->overwritten);
    } else {
        ++ring->retained;
    }

    unlock(ring);
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_emit_tracepoint_gpu_op_event(nv_state_t *nv,
                                                       const nv_gpu_op_event_t *event)
{
    // Neither use nor retain the OS_GPU_INFO pointer. This sink has no
    // authority to attribute this event to a PCI function or claim the GPU.
    (void)nv;
    return emit(&operational_trace, event);
}

static int snapshot(struct TraceRing *ring, struct NekoNvTraceSnapshot *out)
{
    if (out == NULL || !try_lock(ring))
        return 0;

    out->retained = ring->retained;
    for (unsigned i = 0; i < NEKO_NV_TRACE_LEVELS; ++i)
        out->accepted_by_level[i] = ring->accepted_by_level[i];
    out->overwritten = ring->overwritten;
    out->dropped_contention = contention_count(ring);
    out->dropped_metadata = ring->dropped_metadata;
    for (unsigned i = 0; i < NEKO_NV_TRACE_CAPACITY; ++i) {
        if (i < ring->retained)
            out->records[i] = ring->records[(ring->oldest + i) % NEKO_NV_TRACE_CAPACITY];
        else
            out->records[i] = (struct NekoNvTraceRecord){0};
    }
    unlock(ring);
    return 1;
}

int neko_nv_trace_snapshot(struct NekoNvTraceSnapshot *out)
{
    return snapshot(&operational_trace, out);
}

static int fixture_check(void)
{
    // Private synthetic fixture only: no event goes into operational_trace.
    struct TraceRing fixture = {0};
    struct NekoNvTraceSnapshot observed = {0};
    nv_gpu_op_event_t input = {
        .category = GPU_OPERATIONAL_EVENT_CATEGORY_DEBUG,
        .severity = OPERATIONAL_EVENT_SEVERITY_INFORMATIONAL,
        .scope = GPU_OPERATIONAL_EVENT_SCOPE_SYSTEM,
        .originator = GPU_OPERATIONAL_EVENT_ORIGINATOR_NONE,
        .group_attributes = OPERATIONAL_EVENT_GROUP_ATTR_SIMULATED_TRUE,
        .log_level = GPU_OPERATIONAL_EVENT_LOG_LEVEL_ALL
    };

    if (emit(&fixture, NULL) != NV_ERR_INVALID_ARGUMENT ||
        emit(&fixture, &input) != NV_ERR_INVALID_ARGUMENT ||
        snapshot(&fixture, NULL) ||
        !snapshot(&fixture, &observed) || observed.retained != 0)
        return 0;

    // Reject malformed metadata without changing the valid-level ABI.
    input.log_level = GPU_OPERATIONAL_EVENT_LOG_LEVEL_TELEMETRY;
    input.category = 0;
    if (emit(&fixture, &input) != NV_OK ||
        !snapshot(&fixture, &observed) || observed.retained != 0 ||
        observed.dropped_metadata != 1)
        return 0;
    input.category = GPU_OPERATIONAL_EVENT_CATEGORY_DEBUG;
    input.severity = OPERATIONAL_EVENT_SEVERITY_ALL;
    if (emit(&fixture, &input) != NV_OK)
        return 0;
    input.severity = OPERATIONAL_EVENT_SEVERITY_INFORMATIONAL;
    input.scope = 0xff;
    if (emit(&fixture, &input) != NV_OK)
        return 0;
    input.scope = GPU_OPERATIONAL_EVENT_SCOPE_SYSTEM;
    input.originator = 1; // reserved
    if (emit(&fixture, &input) != NV_OK ||
        !snapshot(&fixture, &observed) || observed.retained != 0 ||
        observed.dropped_metadata != 4)
        return 0;
    input.originator = GPU_OPERATIONAL_EVENT_ORIGINATOR_NONE;

    // Fill, wrap and verify ordering and all five level buckets. The
    // fixture explicitly carries the simulated attribute, never a real GPU.
    for (unsigned i = 0; i < NEKO_NV_TRACE_CAPACITY + 3; ++i) {
        input.event_code = (NvU16)i;
        input.log_level = (NvU8)((i % NEKO_NV_TRACE_LEVELS + 1) * 10);
        if (emit(&fixture, &input) != NV_OK)
            return 0;
    }

    if (!snapshot(&fixture, &observed) ||
        observed.retained != NEKO_NV_TRACE_CAPACITY || observed.overwritten != 3)
        return 0;
    for (unsigned i = 0; i < NEKO_NV_TRACE_LEVELS; ++i)
        if (observed.accepted_by_level[i] != 7)
            return 0;
    for (unsigned i = 0; i < NEKO_NV_TRACE_CAPACITY; ++i) {
        const struct NekoNvTraceRecord *record = &observed.records[i];
        if (record->event_code != i + 3 ||
            record->log_level != (((i + 3) % NEKO_NV_TRACE_LEVELS + 1) * 10) ||
            record->category != GPU_OPERATIONAL_EVENT_CATEGORY_DEBUG ||
            record->severity != OPERATIONAL_EVENT_SEVERITY_INFORMATIONAL ||
            record->scope != GPU_OPERATIONAL_EVENT_SCOPE_SYSTEM ||
            record->originator != GPU_OPERATIONAL_EVENT_ORIGINATOR_NONE ||
            record->simulated != 1 || record->reserved != 0)
            return 0;
    }

    // Model a nested interrupt while the interrupted ring owner holds the
    // admission token. Neither writer nor snapshot waits for that owner.
    if (!try_lock(&fixture))
        return 0;
    observed.retained = 99;
    int good = emit(&fixture, &input) == NV_OK &&
               !snapshot(&fixture, &observed) &&
               observed.retained == 99;
    unlock(&fixture);
    if (!good || !snapshot(&fixture, &observed) ||
        observed.dropped_contention != 1 || observed.overwritten != 3)
        return 0;

    // Saturation is tested on the private fixture only. No wrap to zero.
    fixture.overwritten = NEKO_NV_TRACE_COUNT_MAX;
    fixture.accepted_by_level[4] = NEKO_NV_TRACE_COUNT_MAX;
    fixture.dropped_metadata = NEKO_NV_TRACE_COUNT_MAX;
    __atomic_store_n(&fixture.dropped_contention, (uint64_t)NEKO_NV_TRACE_COUNT_MAX - 1u,
                     __ATOMIC_RELAXED);
    input.log_level = GPU_OPERATIONAL_EVENT_LOG_LEVEL_ERROR;
    if (emit(&fixture, &input) != NV_OK || !try_lock(&fixture))
        return 0;
    good = emit(&fixture, &input) == NV_OK && emit(&fixture, &input) == NV_OK;
    unlock(&fixture);
    input.originator = 0xff;
    if (!good || emit(&fixture, &input) != NV_OK ||
        !snapshot(&fixture, &observed) || observed.overwritten != NEKO_NV_TRACE_COUNT_MAX ||
        observed.accepted_by_level[4] != NEKO_NV_TRACE_COUNT_MAX ||
        observed.dropped_contention != NEKO_NV_TRACE_COUNT_MAX ||
        observed.dropped_metadata != NEKO_NV_TRACE_COUNT_MAX)
        return 0;
    return 1;
}

int neko_nv_trace_check(void)
{
    struct NekoNvTraceSnapshot live;
    if (!fixture_check() || !neko_nv_trace_snapshot(&live) || live.retained > NEKO_NV_TRACE_CAPACITY)
        return 0;

    // Consume actual live counters without interpreting any vendor event as
    // proof of initialized hardware. Raw metadata is never logged.
    neko_nv_log("[nvidia] operational trace ring: private fixture verified; native summary read (no GPU event fabricated)\n");
    neko_nv_log("[nvidia] native trace retained=");
    neko_nv_log_number(live.retained);
    neko_nv_log(" overwritten=");
    neko_nv_log_number(live.overwritten);
    neko_nv_log(" contention drops=");
    neko_nv_log_number(live.dropped_contention);
    neko_nv_log(" metadata drops=");
    neko_nv_log_number(live.dropped_metadata);
    neko_nv_log(" accepted T/D/N/W/E=");
    for (unsigned i = 0; i < NEKO_NV_TRACE_LEVELS; ++i) {
        if (i != 0)
            neko_nv_log("/");
        neko_nv_log_number(live.accepted_by_level[i]);
    }
    neko_nv_log("\n");
    return 1;
}
