#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Link the version-only control node with its exact active loader epoch.
// The named open remains closed until the kernel commits that same epoch.
// No RM admission, event channel or mapping.
int64_t neko_nv_create_control_device(uint64_t load_epoch);
// Internal committed-epoch query qualified by the actual probe-only stage.
uint64_t neko_nv_control_published_epoch(void);
// Actual linked node, but still active/uncommitted initializer: named open
// must deny admission, with no native File owner created.
int neko_nv_control_precommit_check(uint64_t load_epoch);
// Serialized unpublished retirement only: no named node or live owner.
int neko_nv_control_file_idle(void);
// Integration-only: unpublished actual File fixture completed; exact named
// owner/type/generation still live. No RM or device access grant.
int64_t neko_nv_control_publication_check(void);
// Diagnostic: count successful version checks on the current process's
// readable NVIDIA control fd; returns a normal negative kernel error.
int64_t neko_nv_ctl_checks(int64_t fd);
// Integration-only relation to the actual File's immutable historical
// opener: 0 unavailable, 1 same image, 2 same subject/later exec image,
// 3 different subject. No IDs, credentials, authority or permission lease.
int64_t neko_nv_ctl_principal_check(int64_t fd);
// Native retained-PID exercise on a readable control fd: 0 capture current
// PID, 1 query historical identity, 2 release. Never takes a raw PID pointer.
int64_t neko_nv_ctl_pid_ref(int64_t fd, uint32_t command);

#ifdef __cplusplus
}
#endif
