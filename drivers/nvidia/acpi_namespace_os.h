#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Stable diagnostic encoding, distinct from table inventory. Bits 0..1:
// service unknown/unavailable/ready = 0/1/2. Bits 2..3: rechargeable slot
// unknown/absent/present = 0/1/2. A table-only OS reports 1, not a battery
// observation or a claim that ACPI tables are absent.
#define NEKO_NV_ACPI_NAMESPACE_UNAVAILABLE 1u
#define NEKO_NV_ACPI_RECHARGEABLE_UNKNOWN 0u
uint32_t neko_nv_acpi_namespace_report(void);
void neko_nv_acpi_namespace_contract_failure(void) __attribute__((noreturn));
int neko_nv_acpi_namespace_check(void);
// Exact private vendor SYS_STATIC_CONFIG preflight; never fabricates OBJSYS.
int neko_nv_acpi_static_config_ready(void);
// 1 actual upstream calculation verified; 0 required facts not established;
// -1 mismatch. This is not a full RM or hardware-power authorization.
int neko_nv_acpi_static_config_check(void);

#ifdef __cplusplus
}
#endif
