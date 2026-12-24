// Exact vendor ABI. Unknown maps to a conservative false only at the narrow
// Boolean ABI boundary; callers must not infer proven absence. Full sysConstruct
// must establish needed platform facts before relying on Boolean results.
#include <nv.h>
#include <os-interface.h>
#include "sys_platform.h"

NvBool NV_API_CALL os_is_nvswitch_present(void)
{
    return neko_nv_nvswitch_fact() == NEKO_NV_FACT_YES ? NV_TRUE : NV_FALSE;
}
NvBool NV_API_CALL nv_platform_supports_s0ix(void)
{
    return neko_nv_s0ix_fact() == NEKO_NV_FACT_YES ? NV_TRUE : NV_FALSE;
}
NvBool NV_API_CALL nv_is_chassis_notebook(void)
{
    return neko_nv_notebook_fact() == NEKO_NV_FACT_YES ? NV_TRUE : NV_FALSE;
}
int neko_nv_sys_platform_check(void)
{
    uint32_t r=neko_nv_sys_platform_report();
    uint32_t sw=r&3u, s0=(r>>2)&3u, nb=(r>>4)&3u;
    return !(r>>6) && sw<=NEKO_NV_FACT_YES && s0<=NEKO_NV_FACT_YES && nb<=NEKO_NV_FACT_YES &&
        os_is_nvswitch_present()==(sw==NEKO_NV_FACT_YES) &&
        nv_platform_supports_s0ix()==(s0==NEKO_NV_FACT_YES) &&
        nv_is_chassis_notebook()==(nb==NEKO_NV_FACT_YES) &&
        neko_nv_sys_platform_known()==(sw!=NEKO_NV_FACT_UNKNOWN && s0!=NEKO_NV_FACT_UNKNOWN && nb!=NEKO_NV_FACT_UNKNOWN) &&
        neko_nv_sys_platform_parser_check();
}
