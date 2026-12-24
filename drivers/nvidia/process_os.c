// Build these against the pinned RM OS interface, and exercise the
// platform-independent osGet* wrappers rather than duplicating their ABI.
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#include <rs_access.h>
#include "bridge.h"
#include "process_os.h"

_Static_assert(NEKO_NV_PROCESS_KERNEL == OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD, "kernel flag");
_Static_assert(NEKO_NV_PROCESS_EXITING == OS_CURRENT_PROCESS_FLAG_EXITING, "exit flag");
_Static_assert(sizeof(struct NekoNvProcessInfo) == 56, "native snapshot ABI");

NvU32 NV_API_CALL os_get_current_process_flags(void)
{
    return neko_nv_current_process_flags();
}

void *NV_API_CALL os_get_pid_info(void)
{
    return neko_nv_pidref_acquire();
}

void NV_API_CALL os_put_pid_info(void *pid_info)
{
    if (!neko_nv_pidref_release(pid_info))
        neko_nv_log("[nvidia] invalid retained PID release\n");
}

NV_STATUS NV_API_CALL os_find_ns_pid(void *pid_info, NvU32 *ns_pid)
{
    if (!ns_pid) return NV_ERR_INVALID_ARGUMENT;
    *ns_pid = 0;
    if (!pid_info) return NV_ERR_INVALID_ARGUMENT;
    return neko_nv_pidref_value(pid_info, ns_pid) ? NV_OK : NV_ERR_OBJECT_NOT_FOUND;
}

NvBool NV_API_CALL os_is_init_ns(void)
{
    // Nekotia has one actual PID domain for every process. No translation
    // is required; this does not claim implementation of Linux PID namespace
    // objects, namespace creation, or membership queries.
    return NV_TRUE;
}

NvBool NV_API_CALL os_is_administrator(void)
{
    // The upstream Linux implementation requires CAP_SYS_ADMIN. No such
    // credential/capability state exists in Nekotia, and its compatibility
    // get*id() constants are not evidence of privilege. Deny privileged
    // user paths rather than grant implicit admin, even for ring-0 callers.
    return NV_FALSE;
}

NvBool NV_API_CALL os_check_access(RsAccessRight accessRight)
{
    // Linux requires CAP_PERFMON/CAP_SYS_NICE and denies unrecognized
    // rights. This platform cannot establish either capability. Every
    // request therefore fails closed until a real credential policy exists.
    (void)accessRight;
    return NV_FALSE;
}

NV_STATUS NV_API_CALL os_get_euid(NvU32 *euid)
{
    if (!euid) return NV_ERR_INVALID_ARGUMENT;
    *euid = (NvU32)~0u;
    return NV_ERR_NOT_SUPPORTED;
}

void *neko_nv_pid_token_get(void) { return osGetPidInfo(); }
int neko_nv_pid_token_value(void *token, uint32_t *pid) { return osFindNsPid(token, pid) == NV_OK; }
void neko_nv_pid_token_put(void *token) { osPutPidInfo(token); }

int neko_nv_process_snapshot(struct NekoNvProcessInfo *out)
{
    if (!out) return 0;
    __builtin_memset(out, 0, sizeof(*out));
    out->pid = osGetCurrentProcess();
    out->flags = osGetCurrentProcessFlags();
    osGetCurrentProcessName(out->name, sizeof(out->name));
    out->flat_pid_namespace = osIsInitNs();
    out->administrator = osIsAdministrator();
    for (unsigned i = 0; i < RS_ACCESS_COUNT; ++i)
        if (osCheckAccess(i)) out->access_mask |= 1u << i;
    out->euid_available = os_get_euid(&out->euid) == NV_OK;
    return 1;
}

int neko_nv_process_kernel_check(void)
{
    struct NekoNvProcessInfo info;
    if (!neko_nv_process_snapshot(&info)) return 0;
    void *token = osGetPidInfo();
    int no_user_pid = token == NULL;
    osPutPidInfo(token);
    NvU32 pid = ~0u;
    return no_user_pid && info.pid == 0 && info.name[0] &&
           info.flags == OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD &&
           info.flat_pid_namespace && !info.administrator && !info.access_mask &&
           !info.euid_available && info.euid == (NvU32)~0u &&
           osFindNsPid(NULL, &pid) == NV_ERR_INVALID_ARGUMENT && pid == 0;
}
