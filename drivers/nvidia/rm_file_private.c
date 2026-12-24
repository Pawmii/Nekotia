// Native zero-resource construction of the exact pinned nv_file_private_t.
// Linux nv_alloc_file_private zeroes its private record, initializes event
// synchronization and fileVaLock before any device/client association. The
// native File owns an actual empty record before any RM admission. Only
// the anonymous fixture has a private poll callback; the named control
// File remains version-only and is deliberately not an event channel.
#include <nv.h>
#include <os-interface.h>
#include "core/system.h"
#include "port.h"
#include "rm_file_private.h"
#include "rm_start.h"

struct NativeEventNode {
    struct NativeEventNode *next;
    nv_event_t event;
};
struct NekoNvEmptyFile {
    nv_file_private_t nvfp; // the real upstream structure; never exposed
    nv_alloc_mapping_list_node_t *file_mapping_list;
    struct NativeEventNode *event_data_head, *event_data_tail;
    NvBool dataless_event_pending;
    void *event_lock, *va_lock;
    NvU64 generation;
    NvU32 role; // immutable after construction, not a user identity or authority
};

static NekoNvEmptyFileCounts counts[2];
static NvU64 last_generation;

static NekoNvEmptyFileCounts *role_counts(uint32_t role)
{
    return role == NEKO_NV_EMPTY_ANONYMOUS ? &counts[0] :
           role == NEKO_NV_EMPTY_CONTROL ? &counts[1] : NULL;
}
static void count_add(uint64_t *p) { __atomic_add_fetch(p, 1ull, __ATOMIC_RELAXED); }
static void count_sub(uint64_t *p) { __atomic_sub_fetch(p, 1ull, __ATOMIC_RELAXED); }
int neko_nv_empty_file_counts(uint32_t role, NekoNvEmptyFileCounts *out)
{
    NekoNvEmptyFileCounts *c = role_counts(role);
    if (!out || !c) return 0;
    out->records = __atomic_load_n(&c->records, __ATOMIC_ACQUIRE);
    out->event_locks = __atomic_load_n(&c->event_locks, __ATOMIC_ACQUIRE);
    out->va_locks = __atomic_load_n(&c->va_locks, __ATOMIC_ACQUIRE);
    return 1;
}

int neko_nv_empty_file_all_cold(void)
{
    // Caller is the serialized unpublished loader; never an assertion about
    // the consistency of a concurrent published open/close snapshot.
    NekoNvEmptyFileCounts a, b;
    return neko_nv_empty_file_counts(NEKO_NV_EMPTY_ANONYMOUS, &a) &&
           neko_nv_empty_file_counts(NEKO_NV_EMPTY_CONTROL, &b) &&
           !a.records && !a.event_locks && !a.va_locks &&
           !b.records && !b.event_locks && !b.va_locks;
}

static NvU64 new_generation(void)
{
    NvU64 old = __atomic_load_n(&last_generation, __ATOMIC_RELAXED);
    while (old != ~((NvU64)0)) {
        const NvU64 next = old + 1;
        if (__atomic_compare_exchange_n(&last_generation, &old, next, NV_FALSE,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return next;
    }
    return 0; // saturating; even a failed open burns its generation
}

// This path only owns the record and the two native locks. Partial failure
// reverses exactly the acquired subset; no RM cleanup for an unadmitted file.
static void release_empty_resources(NekoNvEmptyFile *f, NekoNvEmptyFileAttempt *attempt)
{
    NekoNvEmptyFileCounts *c = role_counts(f->role);
    if (f->va_lock) {
        os_free_rwlock(f->va_lock);
        count_sub(&c->va_locks);
        if (attempt) attempt->released |= 4;
    }
    if (f->event_lock) {
        os_free_spinlock(f->event_lock);
        count_sub(&c->event_locks);
        if (attempt) attempt->released |= 2;
    }
    os_free_mem(f);
    count_sub(&c->records);
    if (attempt) attempt->released |= 1;
}

static int create_empty(uint32_t role, uint32_t fail_stage,
                        NekoNvEmptyFileAttempt *attempt, NekoNvEmptyFile **out)
{
    if (!attempt || !out) return -1;
    *attempt = (NekoNvEmptyFileAttempt){0};
    *out = NULL;
    NekoNvEmptyFileCounts *c = role_counts(role);
    if (!c || fail_stage > 3 || (role != NEKO_NV_EMPTY_ANONYMOUS && fail_stage) ||
        neko_nv_in_irq() || !neko_nv_can_sleep() || !neko_nv_port_base_check() ||
        SYS_GET_INSTANCE() || !neko_nv_control_events_check()) return -1;
    NvU64 generation = new_generation();
    if (!generation) return -2;
    NekoNvEmptyFile *f = NULL;
    void *mem = NULL;
    attempt->reached = 1;
    if (fail_stage == 1 || os_alloc_mem(&mem, sizeof(*f)) != NV_OK || !mem) return 0;
    f = mem;
    os_mem_set(f, 0, sizeof(*f));
    f->generation = generation;
    f->role = role;
    count_add(&c->records);
    attempt->acquired |= 1;
    attempt->reached = 2;
    if (fail_stage == 2 || os_alloc_spinlock(&f->event_lock) != NV_OK || !f->event_lock) goto failed;
    count_add(&c->event_locks);
    attempt->acquired |= 2;
    attempt->reached = 3;
    if (fail_stage == 3 || !(f->va_lock = os_alloc_rwlock())) goto failed;
    count_add(&c->va_locks);
    attempt->acquired |= 4;
    *out = f;
    return 1;
failed:
    release_empty_resources(f, attempt);
    return 0;
}

int neko_nv_empty_file_create(uint32_t fail_stage, NekoNvEmptyFileAttempt *attempt,
                              NekoNvEmptyFile **out)
{
    return create_empty(NEKO_NV_EMPTY_ANONYMOUS, fail_stage, attempt, out);
}

int neko_nv_empty_control_file_create(NekoNvEmptyFile **out)
{
    NekoNvEmptyFileAttempt attempt;
    return create_empty(NEKO_NV_EMPTY_CONTROL, 0, &attempt, out);
}

static int valid_owner(const NekoNvEmptyFile *f, uint32_t role)
{
    return f && f->generation && f->role == role && role_counts(role) &&
           f->event_lock && f->va_lock;
}

static int nvfp_empty(const nv_file_private_t *nvfp)
{
    if (nvfp->handles || nvfp->maxHandles || nvfp->deviceInstance || nvfp->gpuInstanceId ||
        nvfp->ctl_nvfp || nvfp->ctl_nvfp_priv || nvfp->register_or_refcount != NVFP_TYPE_NONE ||
        nvfp->event_posting_refcount || nvfp->bCleanupRmapi) return 0;
    for (NvU32 i = 0; i < sizeof(nvfp->metadata); ++i) if (nvfp->metadata[i]) return 0;
    return 1;
}

static int event_empty(const NekoNvEmptyFile *f)
{
    return !f->event_data_head && !f->event_data_tail && !f->dataless_event_pending;
}

uint64_t neko_nv_empty_file_generation(const NekoNvEmptyFile *owner)
{
    return owner ? owner->generation : 0;
}

int neko_nv_empty_file_poll(NekoNvEmptyFile *f, uint32_t role)
{
    if (!valid_owner(f, role)) return -1;
    const NvU64 flags = os_acquire_spinlock(f->event_lock);
    // Real data/dataless state, but no producer is registered. A nonempty
    // private preadmission owner is inconsistent, not a fabricated event.
    const int valid = !!f->event_data_head == !!f->event_data_tail;
    const int pending = f->event_data_head != NULL || f->dataless_event_pending;
    os_release_spinlock(f->event_lock, flags);
    return valid ? pending : -1;
}

int neko_nv_empty_file_check(NekoNvEmptyFile *f, uint32_t role)
{
    if (!valid_owner(f, role) ||
        os_cond_acquire_rwlock_read(f->va_lock) != NV_OK) return 0;
    int ok = !f->file_mapping_list && nvfp_empty(&f->nvfp);
    const NvU64 flags = os_acquire_spinlock(f->event_lock);
    ok = ok && event_empty(f);
    os_release_spinlock(f->event_lock, flags);
    os_release_rwlock_read(f->va_lock);
    return ok;
}

// Caller retains both exact same-role Files throughout. Real read sharing,
// writer exclusion and independent per-File lock ownership, no list mutation.
int neko_nv_empty_file_lock_check(NekoNvEmptyFile *a, NekoNvEmptyFile *b, uint32_t role)
{
    if (a == b || !valid_owner(a, role) || !valid_owner(b, role) || !neko_nv_can_sleep() ||
        os_acquire_rwlock_read(a->va_lock) != NV_OK) return 0;
    NV_STATUS read2 = os_cond_acquire_rwlock_read(a->va_lock);
    NV_STATUS writer = os_cond_acquire_rwlock_write(a->va_lock);
    if (writer == NV_OK) os_release_rwlock_write(a->va_lock);
    if (read2 == NV_OK) os_release_rwlock_read(a->va_lock);
    os_release_rwlock_read(a->va_lock);
    if (read2 != NV_OK || writer != NV_ERR_TIMEOUT_RETRY || os_acquire_rwlock_write(a->va_lock) != NV_OK)
        return 0;
    NV_STATUS reader = os_cond_acquire_rwlock_read(a->va_lock);
    if (reader == NV_OK) os_release_rwlock_read(a->va_lock);
    NV_STATUS writer2 = os_cond_acquire_rwlock_write(a->va_lock);
    if (writer2 == NV_OK) os_release_rwlock_write(a->va_lock);
    NV_STATUS independent = os_cond_acquire_rwlock_write(b->va_lock);
    if (independent == NV_OK) os_release_rwlock_write(b->va_lock);
    os_release_rwlock_write(a->va_lock);
    return reader == NV_ERR_TIMEOUT_RETRY && writer2 == NV_ERR_TIMEOUT_RETRY && independent == NV_OK &&
        neko_nv_empty_file_check(a, role) && neko_nv_empty_file_check(b, role);
}

int neko_nv_empty_file_destroy(NekoNvEmptyFile *f, uint32_t role)
{
    // Only the actual last File close reaches here, after every temporary
    // ref and weak watch are retired. No producer or client can enter. Do
    // not sleep in close, wait for RM or invent a teardown of live resources.
    if (!valid_owner(f, role) ||
        os_cond_acquire_rwlock_write(f->va_lock) != NV_OK) return 0;
    int ok = !f->file_mapping_list && nvfp_empty(&f->nvfp) && event_empty(f);
    os_release_rwlock_write(f->va_lock);
    if (!ok) return 0;
    release_empty_resources(f, NULL);
    return 1;
}
