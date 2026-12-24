#pragma once
#include <stdarg.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Kernel-style integer/string formatting, with snprintf length semantics.
int neko_nv_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args);
int neko_nv_public_vsnprintf(char *buf, uint32_t size, const char *fmt, va_list args);
int neko_nv_log_start(void);
int neko_nv_log_stop(void);
int neko_nv_log_check(void);
void neko_nv_log_apply_registry(void);

#ifdef __cplusplus
}
#endif
