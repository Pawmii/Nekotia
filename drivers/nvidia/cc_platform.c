// Exact NVIDIA OS-interface data ABI. The vendor's osInitSystemStaticConfig
// has no "unknown" representation. These symbols must not be consumed before
// the independent provenance gate succeeds. The conservative initial guards
// are deliberately true, not a false declaration that disables protections;
// they are NOT a report of enabled modes when the gate is closed.
#include <nv.h>
#include <os-interface.h>
#include "cc_platform.h"
#include "bridge.h"

NvBool os_cc_enabled = NV_TRUE;
NvBool os_cc_sev_snp_enabled = NV_TRUE;
NvBool os_cc_sme_enabled = NV_TRUE;
NvBool os_cc_snp_vtom_enabled = NV_TRUE;
NvBool os_cc_tdx_enabled = NV_TRUE;

static struct NekoNvCcReport captured;
static NvBool started, published;

static int absent(uint32_t state)
{
    return state == NEKO_NV_CC_NOT_EXPOSED || state == NEKO_NV_CC_INACTIVE;
}

static int valid_report(const struct NekoNvCcReport *r)
{
    if (r->vendor > NEKO_NV_CC_AMD || r->hypervisor > NEKO_NV_CC_HV_OTHER ||
        r->guest_memory > NEKO_NV_CC_ACTIVE || r->memory_encryption > NEKO_NV_CC_ACTIVE ||
        r->sev_snp > NEKO_NV_CC_ACTIVE || r->snp_vtom > NEKO_NV_CC_ACTIVE ||
        r->tdx > NEKO_NV_CC_ACTIVE || r->publishable > 1)
        return 0;
    // C bridge duplicates only the publication condition, not CPUID policy.
    int ordinary = r->hypervisor == NEKO_NV_CC_HV_NONE ||
                   r->hypervisor == NEKO_NV_CC_HV_KVM ||
                   r->hypervisor == NEKO_NV_CC_HV_TCG;
    int all_absent = (r->vendor == NEKO_NV_CC_INTEL || r->vendor == NEKO_NV_CC_AMD) &&
        ordinary && absent(r->guest_memory) && absent(r->memory_encryption) &&
        absent(r->sev_snp) && absent(r->snp_vtom) && absent(r->tdx);
    return (int)r->publishable == all_absent;
}

static int equal_report(const struct NekoNvCcReport *a, const struct NekoNvCcReport *b)
{
    return a->vendor == b->vendor && a->hypervisor == b->hypervisor &&
           a->max_basic_leaf == b->max_basic_leaf && a->max_extended_leaf == b->max_extended_leaf &&
           a->amd_capabilities == b->amd_capabilities &&
           a->guest_memory == b->guest_memory && a->memory_encryption == b->memory_encryption &&
           a->sev_snp == b->sev_snp && a->snp_vtom == b->snp_vtom && a->tdx == b->tdx &&
           a->publishable == b->publishable;
}

static const char *feature_name(uint32_t state)
{
    switch (state) {
        case NEKO_NV_CC_NOT_EXPOSED: return "not exposed";
        case NEKO_NV_CC_INACTIVE: return "inactive";
        case NEKO_NV_CC_SUPPORTED_UNKNOWN: return "supported, activation unknown";
        case NEKO_NV_CC_ACTIVE: return "active";
        default: return "unknown";
    }
}

static void log_feature(const char *name, uint32_t state)
{
    neko_nv_log("[nvidia] CC CPU view ");
    neko_nv_log(name);
    neko_nv_log(": ");
    neko_nv_log(feature_name(state));
    neko_nv_log("\n");
}

int neko_nv_cc_platform_start(void)
{
    if (started) return 1; // immutable report, subsequent readiness checks remeasure
    struct NekoNvCcReport r;
    neko_nv_cc_native_report(&r);
    if (!neko_nv_cc_native_check() || !valid_report(&r)) return 0;
    captured = r;
    if (r.publishable) {
        // The current guest CPU view establishes every required feature
        // inactive/not exposed. This is not a claim about host memory encryption.
        os_cc_enabled = !absent(r.guest_memory);
        os_cc_sme_enabled = !absent(r.memory_encryption);
        os_cc_sev_snp_enabled = !absent(r.sev_snp);
        os_cc_snp_vtom_enabled = !absent(r.snp_vtom);
        os_cc_tdx_enabled = !absent(r.tdx);
        published = NV_TRUE;
    }
    started = NV_TRUE;
    log_feature("guest memory", r.guest_memory);
    log_feature("memory encryption", r.memory_encryption);
    log_feature("SEV-SNP", r.sev_snp);
    log_feature("SNP-vTOM", r.snp_vtom);
    log_feature("TDX", r.tdx);
    neko_nv_log(published ?
        "[nvidia] CC static-config prerequisite established (current CPU view only)\n" :
        "[nvidia] CC static-config prerequisite blocked; no full RM initialization\n");
    return 1;
}

int neko_nv_cc_platform_ready(void)
{
    if (!started || !published) return 0;
    struct NekoNvCcReport now;
    neko_nv_cc_native_report(&now);
    return valid_report(&now) && now.publishable && equal_report(&captured, &now) &&
           !os_cc_enabled && !os_cc_sme_enabled && !os_cc_sev_snp_enabled &&
           !os_cc_snp_vtom_enabled && !os_cc_tdx_enabled;
}

int neko_nv_cc_platform_check(void)
{
    if (!started || !neko_nv_cc_native_check()) return 0;
    struct NekoNvCcReport now;
    neko_nv_cc_native_report(&now);
    if (!valid_report(&now) || !equal_report(&captured, &now)) return 0;
    if (captured.publishable) return neko_nv_cc_platform_ready();
    // The data ABI remains unpublished on unknown or active modes. Verify
    // the start gate is false, not silent conversion to a nonconfidential OS.
    return !neko_nv_cc_platform_ready() && os_cc_enabled && os_cc_sme_enabled &&
           os_cc_sev_snp_enabled && os_cc_snp_vtom_enabled && os_cc_tdx_enabled;
}
