#pragma once
#include <stdarg.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Kernel-style integer/string formatting, with snprintf length semantics.
int neko_nv_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args);
int neko_nv_public_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args);
// Native sink/record ownership is independent from the upstream logger.
// Lifecycle entry points are serialized by the loader before publication;
// they must never operate on a published driver or active OBJSYS.
int neko_nv_log_sink_start(void);
int neko_nv_log_sink_check(void);
int neko_nv_log_sink_stop(void);
int neko_nv_log_resources_live(void);
// The exact existing native owner, returning actual pinned NV_STATUS.
uint32_t neko_nv_log_vendor_start_status(void);
int neko_nv_log_vendor_start(void);
int neko_nv_log_vendor_stop(void);
int neko_nv_log_vendor_absent(void);
int neko_nv_log_vendor_state_check(void);
int neko_nv_log_vendor_ref_check(void);
int neko_nv_log_start(void);
int neko_nv_log_stop(void);
int neko_nv_log_check(void);
void neko_nv_log_apply_registry(void);

#ifdef __cplusplus
}
#endif
