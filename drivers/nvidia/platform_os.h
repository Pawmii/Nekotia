#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Native backends for exact pinned NVIDIA callbacks.
uint64_t neko_nv_native_page_size(void);
const char *neko_nv_kernel_version(void);
void neko_nv_log_xid(uint32_t xid);
uint32_t neko_nv_stack_dump(void);
void neko_nv_bugcheck(uint32_t code) __attribute__((noreturn));
int neko_nv_integration_test(void);
uint64_t neko_nv_platform_uptime(void);
int neko_nv_time_handoff_check(void);

// Invokes the real NVIDIA ABI with native data and records diagnostic
// evidence. Synthetic Xid and stack log only in integration-test boot.
int neko_nv_platform_check(void);

#ifdef __cplusplus
}
#endif
