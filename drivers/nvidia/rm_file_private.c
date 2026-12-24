// Native zero-resource construction of the exact pinned nv_file_private_t.
// Linux nv_alloc_file_private zeroes its private record, initializes event
// synchronization and fileVaLock before any device/client association. The
// private Nekotia File uses real native readiness/watch lifetime instead of
// pretending the Linux event waitqueue is an NVPort completion.
#include <nv.h>
#include <os-interface.h>
#include "core/system.h"
#include "port.h"
#include "rm_file_private.h"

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
};

static NvU32 live_records, live_event_locks, live_va_locks;

static void count_add(NvU32 *p) { __atomic_add_fetch(p, 1, __ATOMIC_RELAXED); }
static void count_sub(NvU32 *p) { __atomic_sub_fetch(p, 1, __ATOMIC_RELAXED); }
void neko_nv_empty_file_counts(NekoNvEmptyFileCounts *out)
{
    if (!out) return;
    out->records = __atomic_load_n(&live_records, __ATOMIC_ACQUIRE);
    out->event_locks = __atomic_load_n(&live_event_locks, __ATOMIC_ACQUIRE);
    out->va_locks = __atomic_load_n(&live_va_locks, __ATOMIC_ACQUIRE);
}

// This path only owns the record and the two native locks. Partial failure
// reverses exactly the acquired subset; no RM cleanup for an unadmitted file.
static void release_empty_resources(NekoNvEmptyFile *f, NekoNvEmptyFileAttempt *attempt)
{
    if (!f) return;
    if (f->va_lock) {
        os_free_rwlock(f->va_lock);
        count_sub(&live_va_locks);
        if (attempt) attempt->released |= 4;
    }
    if (f->event_lock) {
        os_free_spinlock(f->event_lock);
        count_sub(&live_event_locks);
        if (attempt) attempt->released |= 2;
    }
    os_free_mem(f);
    count_sub(&live_records);
    if (attempt) attempt->released |= 1;
}

int neko_nv_empty_file_create(uint64_t generation, uint32_t fail_stage,
                              NekoNvEmptyFileAttempt *attempt, NekoNvEmptyFile **out)
{
    if (!attempt || !out) return -1;
    *attempt = (NekoNvEmptyFileAttempt){0};
    *out = NULL;
    if (!generation || fail_stage > 3 || !neko_nv_can_sleep() ||
        !neko_nv_port_base_check() || SYS_GET_INSTANCE()) return -1;
    NekoNvEmptyFile *f = NULL;
    void *mem = NULL;
    attempt->reached = 1;
    if (fail_stage == 1 || os_alloc_mem(&mem, sizeof(*f)) != NV_OK || !mem) return 0;
    f = mem;
    os_mem_set(f, 0, sizeof(*f));
    f->generation = generation;
    count_add(&live_records);
    attempt->acquired |= 1;
    attempt->reached = 2;
    if (fail_stage == 2 || os_alloc_spinlock(&f->event_lock) != NV_OK || !f->event_lock) goto failed;
    count_add(&live_event_locks);
    attempt->acquired |= 2;
    attempt->reached = 3;
    if (fail_stage == 3 || !(f->va_lock = os_alloc_rwlock())) goto failed;
    count_add(&live_va_locks);
    attempt->acquired |= 4;
    *out = f;
    return 1;
failed:
    release_empty_resources(f, attempt);
    return 0;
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

int neko_nv_empty_file_poll(NekoNvEmptyFile *f)
{
    if (!f || !f->generation || !f->event_lock) return -1;
    const NvU64 flags = os_acquire_spinlock(f->event_lock);
    // Real data/dataless state, but no producer is registered. A nonempty
    // private preadmission owner is inconsistent, not a fabricated event.
    const int valid = !!f->event_data_head == !!f->event_data_tail;
    const int pending = f->event_data_head != NULL || f->dataless_event_pending;
    os_release_spinlock(f->event_lock, flags);
    return valid ? pending : -1;
}

int neko_nv_empty_file_check(NekoNvEmptyFile *f)
{
    if (!f || !f->generation || !f->event_lock || !f->va_lock ||
        os_cond_acquire_rwlock_read(f->va_lock) != NV_OK) return 0;
    int ok = !f->file_mapping_list && nvfp_empty(&f->nvfp);
    const NvU64 flags = os_acquire_spinlock(f->event_lock);
    ok = ok && event_empty(f);
    os_release_spinlock(f->event_lock, flags);
    os_release_rwlock_read(f->va_lock);
    return ok;
}

// Caller retains both exact anonymous Files throughout. Real read sharing,
// writer exclusion and independent per-File lock ownership, no list mutation.
int neko_nv_empty_file_lock_check(NekoNvEmptyFile *a, NekoNvEmptyFile *b)
{
    if (!a || !b || a == b || !a->va_lock || !b->va_lock || !neko_nv_can_sleep() ||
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
        neko_nv_empty_file_check(a) && neko_nv_empty_file_check(b);
}

int neko_nv_empty_file_destroy(NekoNvEmptyFile *f)
{
    // Only the actual last File close reaches here, after every temporary
    // ref and weak watch are retired. No producer or client can enter. Do
    // not sleep in close, wait for RM or invent a teardown of live resources.
    if (!f || !f->generation || !f->event_lock || !f->va_lock ||
        os_cond_acquire_rwlock_write(f->va_lock) != NV_OK) return 0;
    int ok = !f->file_mapping_list && nvfp_empty(&f->nvfp) && event_empty(f);
    os_release_rwlock_write(f->va_lock);
    if (!ok) return 0;
    release_empty_resources(f, NULL);
    return 1;
}
