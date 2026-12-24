// Exact pinned 620.73.04 kernel-open/nvidia/nv-acpi.c no-NV_LINUX_ACPI_EVENTS_SUPPORTED
// branch: no namespace methods available, status APIs return NOT_SUPPORTED
// without output mutation, and the battery Boolean is false as availability
// fallback. This OS still discovers static ACPI tables. Physical battery
// slot knowledge remains UNKNOWN; this is no battery/power policy bypass.
#include "core/core.h"
#include "core/system.h"
#include "os/os.h"
#include <nv.h>
#include <os-interface.h>
#include "acpi_namespace_os.h"
#include "cc_platform.h"
#include "sys_platform.h"

static int no_namespace_service(void)
{
    return neko_nv_acpi_namespace_report() ==
        (NEKO_NV_ACPI_NAMESPACE_UNAVAILABLE | (NEKO_NV_ACPI_RECHARGEABLE_UNKNOWN << 2));
}

static NV_STATUS no_method(void)
{
    // If a future namespace implementation changes the profile, this old
    // bridge is not a method executor. Refuse it rather than silently claim
    // that the service itself is absent.
    return no_namespace_service() ? NV_ERR_NOT_SUPPORTED : NV_ERR_INVALID_STATE;
}

NvBool NV_API_CALL nv_acpi_is_battery_present(void)
{
    if (!no_namespace_service())
        neko_nv_acpi_namespace_contract_failure();
    // Exact vendor no-interface Boolean. Not a statement about a physical
    // rechargeable slot. Unknown chassis blocks the static-config consumer.
    return NV_FALSE;
}

// Exact pinned nv-acpi.c no-NV_LINUX_ACPI_EVENTS_SUPPORTED branch.
// These callbacks represent the absence of an AML method registration
// service, not an assertion about physical power resources or battery.
void NV_API_CALL nv_acpi_methods_init(NvU32 *handles_present)
{
    if (!no_namespace_service() || !handles_present)
        neko_nv_acpi_namespace_contract_failure();
    *handles_present = 0; // no registered method/event handle
}

void NV_API_CALL nv_acpi_methods_uninit(void)
{
    if (!no_namespace_service())
        neko_nv_acpi_namespace_contract_failure();
    // No registered native namespace/event object exists to release.
}

NV_STATUS NV_API_CALL nv_acpi_get_powersource(NvU32 *ac_plugged)
{
    return no_method(); // leave the actual AC-source output untouched
}

NV_STATUS NV_API_CALL nv_acpi_d3cold_dsm_for_upstream_port(nv_state_t *nv, NvU8 *guid,
    NvU32 revision, NvU32 subfunction, NvU32 *data)
{
    return no_method(); // no upstream-port AML operation or output mutation
}

NV_STATUS NV_API_CALL nv_acpi_ddc_method(nv_state_t *nv, void *edid, NvU32 *size, NvBool multi)
{
    return no_method();
}
NV_STATUS NV_API_CALL nv_acpi_dod_method(nv_state_t *nv, NvU32 *out, NvU32 *size)
{
    return no_method();
}
NV_STATUS NV_API_CALL nv_acpi_dsm_method(nv_state_t *nv, NvU8 *guid, NvU32 rev,
    NvBool nvpcf, NvU32 subfunction, void *input, NvU16 input_size,
    NvU32 *status, void *out, NvU16 *size)
{
    return no_method();
}
NV_STATUS NV_API_CALL nv_acpi_mux_method(nv_state_t *nv, NvU32 *inout, NvU32 id, const char *method)
{
    return no_method();
}
NV_STATUS NV_API_CALL nv_acpi_rom_method(nv_state_t *nv, NvU32 *in, NvU32 *out)
{
    return no_method();
}

int neko_nv_acpi_namespace_check(void)
{
    __typeof__(&nv_acpi_is_battery_present) volatile battery = nv_acpi_is_battery_present;
    __typeof__(&nv_acpi_ddc_method) volatile ddc = nv_acpi_ddc_method;
    __typeof__(&nv_acpi_dod_method) volatile dod = nv_acpi_dod_method;
    __typeof__(&nv_acpi_dsm_method) volatile dsm = nv_acpi_dsm_method;
    __typeof__(&nv_acpi_mux_method) volatile mux_method = nv_acpi_mux_method;
    __typeof__(&nv_acpi_rom_method) volatile rom = nv_acpi_rom_method;
    __typeof__(&nv_acpi_methods_init) volatile methods_init = nv_acpi_methods_init;
    __typeof__(&nv_acpi_methods_uninit) volatile methods_uninit = nv_acpi_methods_uninit;
    __typeof__(&nv_acpi_get_powersource) volatile power_source = nv_acpi_get_powersource;
    __typeof__(&nv_acpi_d3cold_dsm_for_upstream_port) volatile upstream_d3 = nv_acpi_d3cold_dsm_for_upstream_port;
    if (!no_namespace_service() || battery() != NV_FALSE)
        return 0;
    NvU32 handles = 0xffffffffu;
    methods_init(&handles);
    if (handles != 0) return 0;
    // No live method handle exists. Teardown is the exact absent-service
    // lifecycle, never a simulated AML method registration.
    methods_uninit();
    methods_uninit();
    // Calls through the real typed ABI, not optimizer-folded stand-ins.
    // Exercise the real vendor-visible signatures, including optional/null
    // outputs. No method is executed or real device supplied. The official
    // no-namespace profile does not modify *any* input/output buffer.
    NvU8 guid[16], input[8], out[32];
    for (unsigned i = 0; i < sizeof(guid); ++i) guid[i] = 0x31;
    for (unsigned i = 0; i < sizeof(input); ++i) input[i] = 0x52;
    for (unsigned i = 0; i < sizeof(out); ++i) out[i] = 0x73;
    NvU32 ddc_bytes = sizeof(out), words[2] = {0x11223344u, 0xaabbccddu};
    NvU32 dod_bytes = sizeof(words), rom_in[2] = {0, 4}, rom_out[2] = {0x99, 0x88};
    NvU32 status = 0x12345678u, mux = 0x55667788u;
    NvU32 ac_source = 0x31415926u, d3_data = 0x27182818u;
    NvU16 dsm_bytes = sizeof(out);
    if (ddc(NULL, out, &ddc_bytes, NV_TRUE) != NV_ERR_NOT_SUPPORTED ||
        dod(NULL, words, &dod_bytes) != NV_ERR_NOT_SUPPORTED ||
        dsm(NULL, guid, 1, NV_FALSE, 0, input, sizeof(input),
                           &status, out, &dsm_bytes) != NV_ERR_NOT_SUPPORTED ||
        mux_method(NULL, &mux, 0, "MXDS") != NV_ERR_NOT_SUPPORTED ||
        rom(NULL, rom_in, rom_out) != NV_ERR_NOT_SUPPORTED ||
        power_source(&ac_source) != NV_ERR_NOT_SUPPORTED ||
        upstream_d3(NULL, guid, 4, 0, &d3_data) != NV_ERR_NOT_SUPPORTED ||
        power_source(NULL) != NV_ERR_NOT_SUPPORTED ||
        upstream_d3(NULL, NULL, 0, 0, NULL) != NV_ERR_NOT_SUPPORTED ||
        ac_source != 0x31415926u || d3_data != 0x27182818u ||
        ddc(NULL, NULL, NULL, NV_FALSE) != NV_ERR_NOT_SUPPORTED ||
        dod(NULL, NULL, NULL) != NV_ERR_NOT_SUPPORTED ||
        dsm(NULL, NULL, 0, NV_FALSE, 0, NULL, 0, NULL, NULL, NULL) != NV_ERR_NOT_SUPPORTED ||
        mux_method(NULL, NULL, 0, NULL) != NV_ERR_NOT_SUPPORTED ||
        rom(NULL, NULL, NULL) != NV_ERR_NOT_SUPPORTED ||
        ddc_bytes != sizeof(out) || dod_bytes != sizeof(words) || dsm_bytes != sizeof(out) ||
        words[0] != 0x11223344u || words[1] != 0xaabbccddu ||
        rom_in[0] != 0 || rom_in[1] != 4 || rom_out[0] != 0x99 || rom_out[1] != 0x88 ||
        status != 0x12345678u || mux != 0x55667788u)
        return 0;
    for (unsigned i = 0; i < sizeof(guid); ++i) if (guid[i] != 0x31) return 0;
    for (unsigned i = 0; i < sizeof(input); ++i) if (input[i] != 0x52) return 0;
    for (unsigned i = 0; i < sizeof(out); ++i) if (out[i] != 0x73) return 0;
    return 1;
}

int neko_nv_acpi_static_config_ready(void)
{
    const NvU32 chassis = neko_nv_notebook_fact();
    // Both native facts and the CC ABI are gated before the vendor's
    // Boolean expression. No unknown platform fact enters full startup.
    return no_namespace_service() && neko_nv_cc_platform_ready() &&
           neko_nv_sys_platform_known() && (chassis == NEKO_NV_FACT_YES || chassis == NEKO_NV_FACT_NO);
}

int neko_nv_acpi_static_config_check(void)
{
    if (!neko_nv_acpi_static_config_ready()) return 0;
    const NvU32 chassis = neko_nv_notebook_fact();
    if (chassis != NEKO_NV_FACT_NO && chassis != NEKO_NV_FACT_YES) return 0;
    // Actual first constructor substep. sysConstruct initializes these
    // exact bytes then calls the vendor osInitSystemStaticConfig. Our
    // private output never publishes a fake g_pSys or activates hardware.
    SYS_STATIC_CONFIG config = {0};
    osInitSystemStaticConfig(&config);
    if (!neko_nv_acpi_static_config_ready()) return 0;
    if (config.bIsNotebook != (chassis == NEKO_NV_FACT_YES) || config.initialSliFlags ||
        config.bOsCCEnabled || config.bOsCCSevSnpEnabled || config.bOsCCSmeEnabled ||
        config.bOsCCSnpVtomEnabled || config.bOsCCTdxEnabled) return -1;
    return 1;
}
