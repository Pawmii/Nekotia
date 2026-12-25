#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NEKO_NV_PROCESS_KERNEL  1u
#define NEKO_NV_PROCESS_EXITING 2u

// Native diagnostic, no kernel addresses or credentials inferred from the
// Linux compatibility layer. euid_available=0 means euid is UINT32_MAX.
struct NekoNvProcessInfo {
    uint32_t pid, flags, flat_pid_namespace, administrator, access_mask;
    uint32_t euid, euid_available, reserved;
    char name[24];
};
int neko_nv_process_snapshot(struct NekoNvProcessInfo *out);
int64_t neko_nv_process_info(uint64_t user_address);
int neko_nv_process_kernel_check(void);

// Current-only PID capture, query and release via the real upstream
// osGetPidInfo/osFindNsPid/osPutPidInfo wrappers. Token is kernel-internal.
void *neko_nv_pid_token_get(void);
int neko_nv_pid_token_value(void *token, uint32_t *pid);
void neko_nv_pid_token_put(void *token);

// Kernel-private historical observation of an actual caller. Subject is
// nonrecycled for the Process lifetime; image changes on committed exec.
// No Process pointer, credential, authorization or live-operation lease.
struct NekoNvPrincipalReceipt {
    uint64_t subject, image;
    uint32_t pid, reserved;
};
// 1 = observed current live user caller, 0 = all-zero/unavailable. Caller
// supplies kernel storage only. Never expose this receipt to userspace.
int neko_nv_current_principal(struct NekoNvPrincipalReceipt *out);

// Native backends; not user APIs.
uint32_t neko_nv_current_process_flags(void);
void *neko_nv_pidref_acquire(void);
int neko_nv_pidref_value(void *token, uint32_t *pid);
int neko_nv_pidref_release(void *token);

#ifdef __cplusplus
}
#endif
