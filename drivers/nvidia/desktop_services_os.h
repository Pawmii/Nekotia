#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Exact native availability report, two bits per service:
// I2C adapter registration, device runtime PM, kernel suspend notifiers.
// Unknown=0, genuinely unavailable=1, available=2.
#define NEKO_NV_SERVICE_UNAVAILABLE 1u
#define NEKO_NV_SERVICE_I2C_SHIFT 0u
#define NEKO_NV_SERVICE_PM_SHIFT 2u
#define NEKO_NV_SERVICE_NOTIFIER_SHIFT 4u
uint32_t neko_nv_desktop_services_report(void);
void neko_nv_desktop_service_contract_failure(void) __attribute__((noreturn));
int neko_nv_desktop_services_check(void);

#ifdef __cplusplus
}
#endif
