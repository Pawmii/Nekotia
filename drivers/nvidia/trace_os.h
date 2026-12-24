#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEKO_NV_TRACE_CAPACITY 32u
#define NEKO_NV_TRACE_LEVELS 5u
#define NEKO_NV_TRACE_COUNT_MAX UINT32_MAX

// Redacted, module-local operational metadata only. No device identity,
// UUID, trace/instance identifiers, timestamps, pointers, register addresses,
// module signatures, or raw firmware/event payload. A vendor-reported
// simulated event remains marked as such; this is not a hardware proof.
struct NekoNvTraceRecord {
    uint16_t category;
    uint16_t event_code;
    uint8_t severity;
    uint8_t scope;
    uint8_t originator;
    uint8_t log_level;
    uint8_t simulated;
    uint8_t reserved;
};

// Kernel-only non-destructive snapshot. Retained entries are chronological
// (oldest first), remaining slots zeroed. Counts saturate independently at
// NEKO_NV_TRACE_COUNT_MAX. The producer's contention counter is sampled
// atomically; all other counters/records are a coherent locked snapshot.
// accepted_by_level indices: telemetry, diagnostic, notice, warning, error.
struct NekoNvTraceSnapshot {
    uint32_t retained;
    uint32_t accepted_by_level[NEKO_NV_TRACE_LEVELS];
    uint32_t overwritten;
    uint32_t dropped_contention;
    uint32_t dropped_metadata;
    struct NekoNvTraceRecord records[NEKO_NV_TRACE_CAPACITY];
};

// Returns 1 on a snapshot, 0 on busy/invalid out (unchanged). No waiting in
// an interrupt or logging in the producer. The snapshot must be kernel-owned.
int neko_nv_trace_snapshot(struct NekoNvTraceSnapshot *out);

// Uses an isolated fixture ring, then reads the actual live summary.
// Does not inject a made-up event into the production transport.
int neko_nv_trace_check(void);

#ifdef __cplusplus
}
#endif
