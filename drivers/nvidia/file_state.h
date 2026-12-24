#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Publish the version-negotiation control node, with native per-open state.
int64_t neko_nv_create_control_device(void);
// Diagnostic: count successful version checks on the current process's
// readable NVIDIA control fd; returns a normal negative kernel error.
int64_t neko_nv_ctl_checks(int64_t fd);

#ifdef __cplusplus
}
#endif
