#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Publish the version-negotiation control node, with native per-open state.
int64_t neko_nv_create_control_device(void);
// Integration-only: unpublished actual File fixture completed; exact named
// owner/type/generation still live. No RM or device access grant.
int64_t neko_nv_control_publication_check(void);
// Diagnostic: count successful version checks on the current process's
// readable NVIDIA control fd; returns a normal negative kernel error.
int64_t neko_nv_ctl_checks(int64_t fd);
// Native retained-PID exercise on a readable control fd: 0 capture current
// PID, 1 query historical identity, 2 release. Never takes a raw PID pointer.
int64_t neko_nv_ctl_pid_ref(int64_t fd, uint32_t command);

#ifdef __cplusplus
}
#endif
