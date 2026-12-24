#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Native private empty-record lifetime only. The pinned nv_file_private_t,
// native VA-list pointer, and event links never cross this opaque boundary.
// No record is attached to a named/user File or a real RM state/device yet.
typedef struct NekoNvEmptyFile NekoNvEmptyFile;
typedef struct {
    uint32_t reached, acquired, released;
} NekoNvEmptyFileAttempt;
typedef struct {
    uint32_t records, event_locks, va_locks;
} NekoNvEmptyFileCounts;

// 1 constructed, 0 allocation failure, -1 invalid/private phase failure.
// fail_stage is an explicit per-call private fixture request (0 = normal).
// No global allocator policy or production failure injection.
int neko_nv_empty_file_create(uint64_t generation, uint32_t fail_stage,
                              NekoNvEmptyFileAttempt *attempt, NekoNvEmptyFile **out);
// Final exclusive File close only. Fails closed rather than freeing a
// nonempty record, live mapping/event, or contended lock.
int neko_nv_empty_file_destroy(NekoNvEmptyFile *owner);
uint64_t neko_nv_empty_file_generation(const NekoNvEmptyFile *owner);
int neko_nv_empty_file_poll(NekoNvEmptyFile *owner); // actual native pending state, no event producer
int neko_nv_empty_file_check(NekoNvEmptyFile *owner);
int neko_nv_empty_file_lock_check(NekoNvEmptyFile *a, NekoNvEmptyFile *b);
void neko_nv_empty_file_counts(NekoNvEmptyFileCounts *out);

// Integration-only prepublication native anonymous File fixture; historical
// scalar status and idle check, no postpublication allocation or RM calls.
int neko_nv_empty_file_fixture(void);
int neko_nv_empty_file_idle(void);
int neko_nv_empty_file_fixture_status(void);

#ifdef __cplusplus
}
#endif
