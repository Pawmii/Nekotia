#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum NekoNvSystemFact {
    NEKO_NV_FACT_UNKNOWN=0, NEKO_NV_FACT_NO=1, NEKO_NV_FACT_YES=2
};
uint32_t neko_nv_nvswitch_fact(void);
uint32_t neko_nv_s0ix_fact(void);
uint32_t neko_nv_notebook_fact(void);
// Packed 2-bit fact states: NVSwitch, S0ix, notebook. No physical addresses.
uint32_t neko_nv_sys_platform_report(void);
int neko_nv_sys_platform_known(void);
int neko_nv_sys_platform_parser_check(void);
int neko_nv_sys_platform_check(void);
#ifdef __cplusplus
}
#endif
