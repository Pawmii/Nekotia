#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Only this prerequisite of coreInitializeRm is wired for now. These calls do
// not construct OBJSYS, enable RM API entry points or initialize any GPU.
int neko_nv_thread_state_start(void);
void neko_nv_thread_state_stop(void);
int neko_nv_thread_state_check(void);
// Read-only actual early assertion latch; never resets reporting.
int neko_nv_early_assertions_clear(void);
// Integration-only private allocation-failure/retry fixture before any
// published control file. Status after publication never arms failures.
int neko_nv_thread_init_failure_check(void);
int neko_nv_thread_init_failure_status(void);
int neko_nv_log_init_failure_check(void);
int neko_nv_log_init_failure_status(void);
int neko_nv_in_irq(void);

#ifdef __cplusplus
}
#endif
