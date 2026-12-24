// Real system capability registration using pinned vendor osRmCapRegisterSys
// and osRmCapUnregister. Native VFS publishes canonical, read-only metadata
// nodes. Do not issue capability FDs: native credential policy is absent.
#include "core/core.h"
#include "core/system.h"
#include "os/os.h"
#include "os/capability.h"
#include <nv.h>
#include <os-interface.h>
#include <os_custom.h>
#include "bridge.h"
#include "caps_os.h"

enum { CAP_NODES_MAX = 64, CAP_NAME_MAX = 63, CAP_PATH_MAX = 256 };
struct nv_cap {
    struct nv_cap *parent, *first_child, *next_child, *next_live;
    NvU32 id, mode, minor;
    NvBool directory;
    char name[CAP_NAME_MAX + 1];
    char path[CAP_PATH_MAX];
};

nv_cap_t *nvidia_caps_root;
static nv_cap_t *live;
static PORT_MUTEX *cap_lock;
// This pre-OBJSYS owner is not a fabricated OBJSYS. A future full system
// constructor must first unregister this stage (and arrange the real root
// lifetime), then call its own osRmCapRegisterSys with the actual OBJ_SYS.
static OS_RM_CAPS *system_caps;
static NvU32 live_count;
static NvBool invariant_failed;
static NvBool root_retiring;
static NvBool handoff_passed;

#define ROOT_PATH "/proc/driver/nvidia/capabilities"
// Pinned 620.73.04 kernel-open/nvidia/nv-caps.c initializes tables in order:
// 1 nvlink entry, 2 MIG global entries, 32 GPU x 15 GI x (1 GI + 8 CI)
// entries, then six system entries. Only the eight actual system files
// below are supported in this pre-OBJSYS metadata stage.
enum { SYS_MINOR_FIRST = 1 + 2 + 32 * 15 * (1 + 8) };
static const struct {
    const char *relative;
    NvU32 minor, mode;
} system_files[] = {
    {"/mig/config", 1, OS_RUSR},
    {"/mig/monitor", 2, OS_RUGO},
    {"/fabric-imex-mgmt", SYS_MINOR_FIRST, OS_RUSR},
    {"/profiler-device", SYS_MINOR_FIRST + 1, OS_RUSR},
    {"/profiler-context", SYS_MINOR_FIRST + 2, OS_RUSR},
    {"/trace-device", SYS_MINOR_FIRST + 3, OS_RUSR},
    {"/wpps-access", SYS_MINOR_FIRST + 4, OS_RUSR},
    {"/mncc-mgmt", SYS_MINOR_FIRST + 5, OS_RUSR},
};

static int equals(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
static nv_cap_t *find_live(const nv_cap_t *p)
{
    for (nv_cap_t *it = live; it; it = it->next_live)
        if (it == p) return it;
    return NULL;
}
static nv_cap_t *find_child(nv_cap_t *parent, const char *name)
{
    for (nv_cap_t *it = parent->first_child; it; it = it->next_child)
        if (equals(it->name, name)) return it;
    return NULL;
}
static int component(const char *name)
{
    if (!name || !*name) return 0;
    for (unsigned i = 0; i <= CAP_NAME_MAX; ++i)
    {
        char c = name[i];
        if (!c) return 1;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
    }
    return 0;
}
static void publish_node(nv_cap_t *n)
{
    if (n->parent)
    {
        n->next_child = n->parent->first_child;
        n->parent->first_child = n;
    }
    n->next_live = live;
    live = n;
    ++live_count;
}
static int supported_file(const char *path, NvU32 mode, NvU32 *minor)
{
    const char *prefix = ROOT_PATH;
    while (*prefix && *path == *prefix) { ++path; ++prefix; }
    if (*prefix) return 0;
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(system_files); ++i)
        if (equals(path, system_files[i].relative) && mode == system_files[i].mode)
        {
            *minor = system_files[i].minor;
            return 1;
        }
    // Do not misrepresent GPU-specific MIG entries as supported here.
    return 0;
}

nv_cap_t *NV_API_CALL os_nv_cap_init(const char *path)
{
    if (!cap_lock || root_retiring || !os_semaphore_may_sleep() ||
        !equals(path, "driver/nvidia"))
        return NULL;
    portSyncMutexAcquire(cap_lock);
    nv_cap_t *n = NULL;
    if (!root_retiring && !live && !nvidia_caps_root && neko_nv_caps_vfs_begin())
    {
        n = portMemAllocNonPaged(sizeof(*n));
        if (n)
        {
            portMemSet(n, 0, sizeof(*n));
            n->directory = NV_TRUE;
            n->mode = OS_RUGO | OS_XUGO;
            n->minor = NV_U32_MAX;
            os_string_copy(n->name, "capabilities");
            os_string_copy(n->path, ROOT_PATH);
            if (neko_nv_caps_vfs_dir(n->path, &n->id))
                publish_node(n);
            else { portMemFree(n); n = NULL; }
        }
        if (!n) (void)neko_nv_caps_vfs_end();
    }
    portSyncMutexRelease(cap_lock);
    return n;
}

static nv_cap_t *create(nv_cap_t *parent, const char *name, int mode, NvBool directory)
{
    if (!cap_lock || !os_semaphore_may_sleep() || !component(name))
        return NULL;
    portSyncMutexAcquire(cap_lock);
    nv_cap_t *n = NULL;
    if (root_retiring || !find_live(parent) || !parent->directory || find_child(parent, name) ||
        live_count >= CAP_NODES_MAX)
        goto done;
    n = portMemAllocNonPaged(sizeof(*n));
    if (!n) goto done;
    portMemSet(n, 0, sizeof(*n));
    n->parent = parent;
    n->directory = directory;
    n->mode = mode;
    n->minor = NV_U32_MAX;
    os_string_copy(n->name, name);
    int len = os_snprintf(n->path, sizeof(n->path), "%s/%s", parent->path, name);
    if (len < 0 || len >= (int)sizeof(n->path))
        goto fail;
    if (directory)
    {
        // The currently reachable system tree has only this one child
        // directory. GPU/MIG partition namespace isn't implemented yet.
        if (parent != nvidia_caps_root || !equals(name, "mig") ||
            mode != (OS_RUGO | OS_XUGO) ||
            !neko_nv_caps_vfs_dir(n->path, &n->id)) goto fail;
    }
    else
    {
        if (!supported_file(n->path, n->mode, &n->minor) ||
            !neko_nv_caps_vfs_file(n->path, n->minor, n->mode, &n->id)) goto fail;
    }
    publish_node(n);
    goto done;
fail:
    portMemFree(n);
    n = NULL;
done:
    portSyncMutexRelease(cap_lock);
    return n;
}

nv_cap_t *NV_API_CALL os_nv_cap_create_dir_entry(nv_cap_t *parent, const char *name, int mode)
{
    return create(parent, name, mode, NV_TRUE);
}
nv_cap_t *NV_API_CALL os_nv_cap_create_file_entry(nv_cap_t *parent, const char *name, int mode)
{
    return create(parent, name, mode, NV_FALSE);
}

void NV_API_CALL os_nv_cap_destroy_entry(nv_cap_t *n)
{
    if (!cap_lock || !os_semaphore_may_sleep())
    {
        invariant_failed = NV_TRUE;
        return;
    }
    portSyncMutexAcquire(cap_lock);
    if (!find_live(n) || n->first_child || (n == nvidia_caps_root && !root_retiring))
    {
        invariant_failed = NV_TRUE;
        goto done;
    }
    // Validate the exact linkage before unlinking the VFS node.
    nv_cap_t **parent_link = NULL;
    if (n->parent)
    {
        if (!find_live(n->parent)) { invariant_failed = NV_TRUE; goto done; }
        parent_link = &n->parent->first_child;
        while (*parent_link && *parent_link != n) parent_link = &(*parent_link)->next_child;
        if (!*parent_link) { invariant_failed = NV_TRUE; goto done; }
    }
    nv_cap_t **live_link = &live;
    while (*live_link && *live_link != n) live_link = &(*live_link)->next_live;
    if (!*live_link) { invariant_failed = NV_TRUE; goto done; }
    // Atomically refuse unowned/replaced VFS IDs; don't leave callbacks
    // attached after module rollback.
    if (!neko_nv_caps_vfs_remove(n->path, n->id))
    {
        invariant_failed = NV_TRUE;
        goto done;
    }
    if (parent_link) *parent_link = n->next_child;
    *live_link = n->next_live;
    if (n == nvidia_caps_root)
        nvidia_caps_root = NULL;
    --live_count;
    portMemFree(n);
done:
    portSyncMutexRelease(cap_lock);
}

// cap_lock held; the root is the only native cap without a parent.
// Root-only verification must also inspect the actual empty VFS directory.
static int root_check_locked(NvBool populated)
{
    if (invariant_failed || root_retiring || !find_live(nvidia_caps_root) ||
        !nvidia_caps_root->directory || nvidia_caps_root->parent ||
        nvidia_caps_root->minor != NV_U32_MAX ||
        nvidia_caps_root->mode != (OS_RUGO | OS_XUGO) ||
        !equals(nvidia_caps_root->path, ROOT_PATH))
        return 0;
    if (!populated && (system_caps || live_count != 1 || live != nvidia_caps_root ||
                       nvidia_caps_root->first_child || nvidia_caps_root->next_live))
        return 0;
    return neko_nv_caps_vfs_root_check(nvidia_caps_root->id, populated);
}

int neko_nv_caps_root_check(void)
{
    if (!cap_lock || SYS_GET_INSTANCE() || !os_semaphore_may_sleep()) return 0;
    portSyncMutexAcquire(cap_lock);
    int ok = root_check_locked(NV_FALSE);
    portSyncMutexRelease(cap_lock);
    return ok;
}

int neko_nv_caps_root_start(void)
{
    if (cap_lock || nvidia_caps_root || system_caps || live || live_count ||
        SYS_GET_INSTANCE() || !portIsInitialized() || !os_semaphore_may_sleep())
        return 0;
    cap_lock = portSyncMutexCreate(portMemAllocatorGetGlobalNonPaged());
    if (!cap_lock) return 0;
    invariant_failed = root_retiring = handoff_passed = NV_FALSE;
    nvidia_caps_root = os_nv_cap_init("driver/nvidia");
    if (nvidia_caps_root && neko_nv_caps_root_check()) return 1;
    // Ordinary allocation failure owns no root and os_nv_cap_init already
    // released its temporary VFS ancestry. Do not free a live, unverified
    // root or its lock as if rollback succeeded.
    if (!nvidia_caps_root && !live && !live_count) {
        (void)neko_nv_caps_vfs_end();
        portSyncMutexDestroy(cap_lock);
        cap_lock = NULL;
    }
    else neko_nv_log("[nvidia] capability root ownership invariant failed\n");
    return 0;
}

int neko_nv_caps_root_stop(void)
{
    // Loader only, after real OBJSYS shutdown (or after the temporary
    // system registration is removed). Never consume children of either.
    if (!cap_lock || SYS_GET_INSTANCE() || !os_semaphore_may_sleep()) return 0;
    portSyncMutexAcquire(cap_lock);
    int ok = root_check_locked(NV_FALSE);
    if (ok) root_retiring = NV_TRUE; // reject new child creation before destroy
    portSyncMutexRelease(cap_lock);
    if (!ok) return 0;
    os_nv_cap_destroy_entry(nvidia_caps_root);
    ok = !live && !live_count && !nvidia_caps_root && !system_caps && !invariant_failed;
    if (!ok || !neko_nv_caps_vfs_end()) return 0;
    portSyncMutexDestroy(cap_lock);
    cap_lock = NULL;
    root_retiring = handoff_passed = NV_FALSE;
    return 1;
}

// Exact system metadata only, before any real adapter directories are
// attached. Both owners use the same native root/child implementations.
static int tree_check_locked(void)
{
    if (live_count != NV_ARRAY_ELEMENTS(system_files) + 2 ||
        !root_check_locked(NV_TRUE))
        return 0;
    nv_cap_t *mig = find_child(nvidia_caps_root, "mig");
    int ok = mig && mig->directory && mig->parent == nvidia_caps_root &&
        neko_nv_caps_vfs_verify(mig->path, mig->id, 1, mig->minor, mig->mode);
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(system_files); ++i)
    {
        char path[CAP_PATH_MAX];
        int len = os_snprintf(path, sizeof(path), "%s%s", ROOT_PATH, system_files[i].relative);
        if (len < 0 || len >= (int)sizeof(path)) return 0;
        nv_cap_t *n = NULL;
        for (nv_cap_t *it = live; it; it = it->next_live)
            if (equals(path, it->path)) { n = it; break; }
        ok &= n && !n->directory && !n->first_child &&
              n->parent == (i < 2 ? mig : nvidia_caps_root) &&
              n->minor == system_files[i].minor && n->mode == system_files[i].mode &&
              neko_nv_caps_vfs_verify(n->path, n->id, 0, n->minor, n->mode);
    }
    return ok;
}

int neko_nv_caps_check(void)
{
    if (!cap_lock || !system_caps || SYS_GET_INSTANCE() || !os_semaphore_may_sleep()) return 0;
    portSyncMutexAcquire(cap_lock);
    int ok = tree_check_locked();
    portSyncMutexRelease(cap_lock);
    return ok;
}

int neko_nv_caps_full_system_check(void)
{
    // Only a future native full loader may call as a positive readiness
    // check, after actual rm_init_rm success and before device attachment.
    // The vendor constructor can continue on metadata registration error.
    // Its real pOsRmCaps must be present; the temporary owner must be absent.
    OBJSYS *sys = SYS_GET_INSTANCE();
    if (!cap_lock || !sys || !sys->pOsRmCaps || system_caps || !os_semaphore_may_sleep())
        return 0;
    portSyncMutexAcquire(cap_lock);
    int ok = tree_check_locked();
    portSyncMutexRelease(cap_lock);
    return ok;
}

static int register_temporary_system(void)
{
    if (!neko_nv_caps_root_check()) return 0;
    if (osRmCapRegisterSys(&system_caps) == NV_OK && system_caps && neko_nv_caps_check())
        return 1;
    if (system_caps) osRmCapUnregister(&system_caps);
    return 0;
}

static int unregister_temporary_system(void)
{
    if (!cap_lock || !system_caps || SYS_GET_INSTANCE()) return 0;
    // Genuine reverse-order vendor cleanup destroys only children. Root
    // native owner remains held; a later OBJSYS may create its own children.
    osRmCapUnregister(&system_caps);
    return neko_nv_caps_root_check();
}

int neko_nv_caps_start(void)
{
    if (!neko_nv_caps_root_start()) return 0;
    if (register_temporary_system()) return 1;
    (void)neko_nv_caps_root_stop();
    return 0;
}

int neko_nv_caps_stop(void)
{
    if (!cap_lock || SYS_GET_INSTANCE()) return 0;
    if (system_caps && !unregister_temporary_system()) return 0;
    return neko_nv_caps_root_stop();
}

int neko_nv_caps_handoff_check(void)
{
    // Integration boot only, called before any control device is public.
    // No full OBJSYS or native authority is ever fabricated by this test.
    if (!neko_nv_caps_vfs_integration() || !neko_nv_caps_check() ||
        neko_nv_caps_full_system_check())
        return 0;
    NvU32 root_id = 0, old_id = 0, new_id = 0;
    portSyncMutexAcquire(cap_lock);
    root_id = nvidia_caps_root->id;
    nv_cap_t *mig = find_child(nvidia_caps_root, "mig");
    nv_cap_t *cfg = mig ? find_child(mig, "config") : NULL;
    if (cfg) old_id = cfg->id;
    portSyncMutexRelease(cap_lock);
    if (!root_id || !old_id || !unregister_temporary_system()) return 0;

    // The actual protected empty root and its exact generation remain.
    // Old metadata identity no longer resolves before a new registration.
    int ok = nvidia_caps_root->id == root_id &&
        !neko_nv_caps_vfs_verify(ROOT_PATH "/mig/config", old_id, 0, 1, OS_RUSR);
    if (!register_temporary_system()) return 0;
    portSyncMutexAcquire(cap_lock);
    mig = find_child(nvidia_caps_root, "mig");
    cfg = mig ? find_child(mig, "config") : NULL;
    if (cfg) new_id = cfg->id;
    ok &= nvidia_caps_root->id == root_id && new_id && new_id != old_id;
    portSyncMutexRelease(cap_lock);
    ok &= !neko_nv_caps_vfs_verify(ROOT_PATH "/mig/config", old_id, 0, 1, OS_RUSR);
    ok &= neko_nv_caps_check() && !neko_nv_caps_full_system_check();
    handoff_passed = ok ? NV_TRUE : NV_FALSE;
    return ok;
}

int neko_nv_caps_handoff_status(void)
{
    // Read-only after control publication: actual boot success and current
    // exact metadata tree, never mutating registrations from an ioctl.
    return neko_nv_caps_vfs_integration() && handoff_passed && neko_nv_caps_check();
}
