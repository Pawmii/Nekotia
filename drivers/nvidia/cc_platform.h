#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum NekoNvCcVendor { NEKO_NV_CC_VENDOR_UNKNOWN, NEKO_NV_CC_INTEL, NEKO_NV_CC_AMD };
enum NekoNvCcHypervisor {
    NEKO_NV_CC_HV_UNKNOWN, NEKO_NV_CC_HV_NONE, NEKO_NV_CC_HV_KVM,
    NEKO_NV_CC_HV_TCG, NEKO_NV_CC_HV_HYPERV, NEKO_NV_CC_HV_OTHER
};
enum NekoNvCcFeature {
    NEKO_NV_CC_UNKNOWN,
    NEKO_NV_CC_NOT_EXPOSED,
    NEKO_NV_CC_INACTIVE,
    NEKO_NV_CC_SUPPORTED_UNKNOWN,
    NEKO_NV_CC_ACTIVE
};

struct NekoNvCcReport {
    uint32_t vendor, hypervisor, max_basic_leaf, max_extended_leaf, amd_capabilities;
    uint32_t guest_memory, memory_encryption, sev_snp, snp_vtom, tdx;
    uint32_t publishable;
};
void neko_nv_cc_native_report(struct NekoNvCcReport *out);
int neko_nv_cc_native_check(void);

// Capture CPU/guest provenance before any static config consumer. A return
// of 1 means the report was captured, NOT that full RM is authorized.
int neko_nv_cc_platform_start(void);
// Mandatory gate before any full RM/sysConstruct path can consume the five
// NvBool data symbols. Never true for unknown or active confidential modes.
int neko_nv_cc_platform_ready(void);
// Diagnostic proves truthful classification even when initialization is blocked.
int neko_nv_cc_platform_check(void);

#ifdef __cplusplus
}
#endif
