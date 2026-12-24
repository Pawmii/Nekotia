// Pinned 620.73.04 ordinary x86 native platform contract only. Linux
// nv_detect_conf_compute_platform (nv.c) sets os_tdisp_enabled only on
// AARCH64 with active CC and CONFIG_TSM_GUEST. Nekotia's x86 kernel has no
// TSM guest framework or protected device mapping service. This does NOT
// establish a device's actual TDI state or say protected hardware is absent.
// Never use this provider to accept an unknown/active confidential platform.
#ifdef NEKO_NV_TDISP_DIAGNOSTIC
#define os_tdisp_enabled neko_nv_fixture_tdisp_enabled
#define os_is_tdisp_tdi_run_state neko_nv_fixture_tdisp_tdi_run_state
#define os_map_device_paddr_range_protected neko_nv_fixture_map_protected
#define neko_nv_tdisp_platform_start neko_nv_tdisp_fixture_start
#define neko_nv_tdisp_platform_ready neko_nv_tdisp_fixture_ready
#define neko_nv_tdisp_platform_check neko_nv_tdisp_fixture_check
#endif
#include <nv.h>
#include <os-interface.h>
#include "bridge.h"
#include "cc_platform.h"
#include "platform_os.h"
#include "tdisp_platform.h"

#if !NVCPU_IS_X86_64 || NVCPU_IS_AARCH64 || !defined(NV_LINUX)
#error "Review the actual pinned confidential-device platform contract for this target"
#endif
#if defined(CONFIG_TSM_GUEST) || defined(CONFIG_TSM_GUEST_MODULE)
#error "Review the actual TSM guest framework before changing the native no-service profile"
#endif

// The upstream Boolean ABI has no Unknown state. Initialize defensively
// like #34; true here is a closed-gate sentinel, NOT a measurement of TDISP
// enablement. Only the independent, conclusive ordinary-platform gate may
// publish false. No full RM consumer exists in the signed probe; the future
// full loader MUST check neko_nv_tdisp_platform_ready before every initial
// admission to the vendor lifecycle (including direct osTdispIsEnabled).
NvBool os_tdisp_enabled = NV_TRUE;
static NvBool started, ordinary_published;

int neko_nv_tdisp_platform_ready(void)
{
    return started && ordinary_published && !os_tdisp_enabled &&
           neko_nv_cc_platform_ready();
}

int neko_nv_tdisp_platform_start(void)
{
    // Serialized native start, before any vendor static/device consumers.
    // Validate the actual captured CPU/guest report even if it is blocked.
    if (!neko_nv_cc_platform_check()) return 0;
    const int ordinary = neko_nv_cc_platform_ready();
    if (started)
        return ordinary == (int)ordinary_published &&
               (ordinary ? !os_tdisp_enabled : os_tdisp_enabled);
    if (ordinary_published || !os_tdisp_enabled) return 0;
    if (ordinary) {
        // Conclusive #34 current view. There is no native TSM guest service;
        // the pinned x86 Linux branch never enables this TDISP mechanism.
        os_tdisp_enabled = NV_FALSE;
        ordinary_published = NV_TRUE;
    }
    started = NV_TRUE;
    neko_nv_log(ordinary ?
        "[nvidia] ordinary x86 CC profile: native TSM/TDISP mapping service unavailable; no TDI or device grant\n" :
        "[nvidia] confidential-device platform admission blocked; TDISP Boolean unpublished\n");
    return 1;
}

NvBool NV_API_CALL os_is_tdisp_tdi_run_state(void *nv_state)
{
    // The pinned os-interface.c first returns false for a NULL state:
    // there is no TDI. No pointer dereference or device probe here.
    if (!nv_state) return NV_FALSE;
    // On unknown/active, the caller has violated the mandatory full-start
    // gate. A false Boolean could select ordinary BAR mapping in
    // RmSetupRegisters; a true Boolean would invent TDI RUN. Neither is
    // safe. Fail stop, do not update any feature, device or protection state.
    if (!neko_nv_tdisp_platform_ready()) {
        neko_nv_log("[nvidia] TDISP run-state query before ordinary platform admission\n");
        neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    }
    // The pinned provider returns false when the *platform* service is not
    // enabled, without inspecting per-device state. No readiness assertion.
    return NV_FALSE;
}

void *NV_API_CALL os_map_device_paddr_range_protected(NvU64 phys_addr, NvU64 size)
{
    // Exact pinned os-interface.c unavailable-export branch. Nekotia has
    // neither protected device mapping primitives nor a TSM guest owner.
    // No arithmetic, address lookup, ordinary mapping, or fallback.
    (void)phys_addr;
    (void)size;
    return NULL;
}

int neko_nv_tdisp_platform_check(void)
{
    if (!neko_nv_integration_test() || !started || !neko_nv_cc_platform_check())
        return 0;
    // A genuine absent device (NULL), never a manufactured nv_state or
    // a control state mislabelled TDI. The unavailable protected map is
    // independent of request geometry and must not map anything.
    // Keep the actual callback invocations in the signed fixture rather
    // than folding the unavailable-service return into a constant test.
    NvBool (NV_API_CALL *volatile run_state)(void *) = os_is_tdisp_tdi_run_state;
    void *(NV_API_CALL *volatile protected_map)(NvU64, NvU64) = os_map_device_paddr_range_protected;
    if (run_state(NULL) != NV_FALSE ||
        protected_map(0, 0) ||
        protected_map(~(NvU64)0, ~(NvU64)0))
        return 0;
    if (neko_nv_cc_platform_ready()) {
        if (!ordinary_published || os_tdisp_enabled ||
            !neko_nv_tdisp_platform_ready()) return 0;
        neko_nv_log("[nvidia] actual ordinary x86 non-CC TDISP service absence verified; protected mapping unavailable, no TDI or DMA grant\n");
        return 1;
    }
    // Actual blocked native report; no synthetic confidential platform and
    // no call to the Boolean for a non-NULL device while the gate is closed.
    if (ordinary_published || !os_tdisp_enabled ||
        neko_nv_tdisp_platform_ready()) return 0;
    neko_nv_log("[nvidia] actual CC platform admission blocked; TDISP Boolean remains unpublished; no device grant\n");
    return 2;
}
