// Pinned official no-service contracts only, not successful GPU suspend,
// I2C transfers, device ownership or hardware power changes. The native
// report independently establishes that these OS services do not exist.
#include <nv.h>
#include <os-interface.h>
#include "bridge.h"
#include "desktop_services_os.h"

#if !defined(NVCPU_X86_64) || !defined(NV_LINUX)
#error "Review native desktop service availability for this vendor target"
#endif
#if defined(NV_PM_RUNTIME_AVAILABLE) || defined(CONFIG_I2C) || defined(CONFIG_I2C_MODULE)
#error "Native service provider required; don't use the absence profile"
#endif

static void require_absent(uint32_t shift)
{
    if (((neko_nv_desktop_services_report() >> shift) & 3u) != NEKO_NV_SERVICE_UNAVAILABLE)
        neko_nv_desktop_service_contract_failure();
}

// nv.c !NV_PM_RUNTIME_AVAILABLE: actual portable rm_init_dynamic_power_management
// selects NV_REG_DYNAMIC_POWER_MANAGEMENT_NEVER when this returns false.
NvBool NV_API_CALL nv_dynamic_power_available(nv_state_t *nv)
{
    require_absent(NEKO_NV_SERVICE_PM_SHIFT);
    return NV_FALSE;
}

// The exact pinned control callbacks do nothing without a runtime PM
// framework. They are not suspend/resume commands and confer no authority.
void NV_API_CALL nv_allow_runtime_suspend(nv_state_t *nv)
{
    require_absent(NEKO_NV_SERVICE_PM_SHIFT);
}

void NV_API_CALL nv_disallow_runtime_suspend(nv_state_t *nv)
{
    require_absent(NEKO_NV_SERVICE_PM_SHIFT);
}

// nv-reg.h configuration is "used when available". The Linux callback
// assumes its real OS notifier implementation exists; our native build
// has no such registration framework. Do not synthesize a completed
// suspend or make the default registry desire into service availability.
NvBool NV_API_CALL os_supports_kernel_suspend_notifiers(void)
{
    require_absent(NEKO_NV_SERVICE_NOTIFIER_SHIFT);
    return NV_FALSE;
}

// Exact pinned nv-i2c.c !CONFIG_I2C && !CONFIG_I2C_MODULE branch.
// RmI2cRemoveGpuPorts only calls delete on an actual non-NULL add result.
void *NV_API_CALL nv_i2c_add_adapter(nv_state_t *nv, NvU32 port)
{
    require_absent(NEKO_NV_SERVICE_I2C_SHIFT);
    return NULL;
}

void NV_API_CALL nv_i2c_del_adapter(nv_state_t *nv, void *data)
{
    require_absent(NEKO_NV_SERVICE_I2C_SHIFT);
    // This profile has never created an adapter. A foreign non-NULL
    // pointer cannot be silently claimed released, dereferenced or freed.
    if (data) neko_nv_desktop_service_contract_failure();
}

int neko_nv_desktop_services_check(void)
{
    __typeof__(&nv_dynamic_power_available) volatile available = nv_dynamic_power_available;
    __typeof__(&nv_allow_runtime_suspend) volatile allow = nv_allow_runtime_suspend;
    __typeof__(&nv_disallow_runtime_suspend) volatile disallow = nv_disallow_runtime_suspend;
    __typeof__(&os_supports_kernel_suspend_notifiers) volatile notifiers = os_supports_kernel_suspend_notifiers;
    __typeof__(&nv_i2c_add_adapter) volatile add = nv_i2c_add_adapter;
    __typeof__(&nv_i2c_del_adapter) volatile remove = nv_i2c_del_adapter;
    const uint32_t absent = (NEKO_NV_SERVICE_UNAVAILABLE << NEKO_NV_SERVICE_I2C_SHIFT) |
                            (NEKO_NV_SERVICE_UNAVAILABLE << NEKO_NV_SERVICE_PM_SHIFT) |
                            (NEKO_NV_SERVICE_UNAVAILABLE << NEKO_NV_SERVICE_NOTIFIER_SHIFT);
    if (neko_nv_desktop_services_report() != absent ||
        available(NULL) != NV_FALSE || notifiers() != NV_FALSE ||
        add(NULL, 0) != NULL || add(NULL, 1) != NULL)
        return 0;
    // Exercise the genuine pinned absent-service control lifecycle, not
    // a real GPU state or a fabricated adapter object. Nothing is enabled,
    // transferred, registered or suspended by these calls.
    allow(NULL);
    disallow(NULL);
    remove(NULL, NULL);
    if (neko_nv_desktop_services_report() != absent ||
        available(NULL) != NV_FALSE || notifiers() != NV_FALSE)
        return 0;
    neko_nv_log("[nvidia] actual native I2C registration, runtime PM and suspend notifier services unavailable; no power or I2C operations performed\n");
    return 1;
}
