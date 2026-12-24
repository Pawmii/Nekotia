#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Actual zero-resource owner for the native anonymous fixture or version-only
// named control File. The pinned nv_file_private_t, native VA list and event
// links never cross this opaque boundary. There is no vendor descriptor getter,
// RM client/device association, event producer, mapping or grant.
typedef struct NekoNvEmptyFile NekoNvEmptyFile;
enum NekoNvEmptyFileRole {
    NEKO_NV_EMPTY_ANONYMOUS = 1,
    NEKO_NV_EMPTY_CONTROL = 2
};
typedef struct {
    uint32_t reached, acquired, released;
} NekoNvEmptyFileAttempt;
typedef struct {
    uint64_t records, event_locks, va_locks;
} NekoNvEmptyFileCounts;

// Both use the same genuine constructor and one nonrecycled generation space.
// 1 constructed, 0 allocation failure, -1 invalid phase, -2 generation exhausted.
// fail_stage belongs only to the private anonymous fixture, never named open.
int neko_nv_empty_file_create(uint32_t fail_stage, NekoNvEmptyFileAttempt *attempt,
                              NekoNvEmptyFile **out);
int neko_nv_empty_control_file_create(NekoNvEmptyFile **out);
// Final exclusive File close only. Requires the exact immutable role and
// actual empty uncontended ownership; never calls full RM cleanup.
int neko_nv_empty_file_destroy(NekoNvEmptyFile *owner, uint32_t role);
uint64_t neko_nv_empty_file_generation(const NekoNvEmptyFile *owner);
int neko_nv_empty_file_poll(NekoNvEmptyFile *owner, uint32_t role);
int neko_nv_empty_file_check(NekoNvEmptyFile *owner, uint32_t role);
int neko_nv_empty_file_lock_check(NekoNvEmptyFile *a, NekoNvEmptyFile *b, uint32_t role);
// Independent role counters are meaningful as an exact aggregate only in the
// serialized unpublished lifecycle. Never compare global counts on live opens.
int neko_nv_empty_file_counts(uint32_t role, NekoNvEmptyFileCounts *out);
int neko_nv_empty_file_all_cold(void);

// Integration-only prepublication anonymous fixture. Historical status ignores
// legitimate later named control owners; all-role idle is prepublication only.
int neko_nv_empty_file_fixture(void);
int neko_nv_empty_file_idle(void);
int neko_nv_empty_file_fixture_status(void);

#ifdef __cplusplus
}
#endif
