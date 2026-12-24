// Native platform report bridge: no hardware configuration writes.
#include <neko/cc_platform.hpp>
#include "cc_platform.h"

using namespace neko::cc_platform;

static_assert(static_cast<uint32_t>(Vendor::Unknown) == NEKO_NV_CC_VENDOR_UNKNOWN);
static_assert(static_cast<uint32_t>(Vendor::Intel) == NEKO_NV_CC_INTEL);
static_assert(static_cast<uint32_t>(Vendor::Amd) == NEKO_NV_CC_AMD);
static_assert(static_cast<uint32_t>(Hypervisor::Unknown) == NEKO_NV_CC_HV_UNKNOWN);
static_assert(static_cast<uint32_t>(Hypervisor::None) == NEKO_NV_CC_HV_NONE);
static_assert(static_cast<uint32_t>(Hypervisor::Kvm) == NEKO_NV_CC_HV_KVM);
static_assert(static_cast<uint32_t>(Hypervisor::Tcg) == NEKO_NV_CC_HV_TCG);
static_assert(static_cast<uint32_t>(Hypervisor::HyperV) == NEKO_NV_CC_HV_HYPERV);
static_assert(static_cast<uint32_t>(Hypervisor::Other) == NEKO_NV_CC_HV_OTHER);
static_assert(static_cast<uint32_t>(Feature::Unknown) == NEKO_NV_CC_UNKNOWN);
static_assert(static_cast<uint32_t>(Feature::NotExposed) == NEKO_NV_CC_NOT_EXPOSED);
static_assert(static_cast<uint32_t>(Feature::Inactive) == NEKO_NV_CC_INACTIVE);
static_assert(static_cast<uint32_t>(Feature::SupportedUnknown) == NEKO_NV_CC_SUPPORTED_UNKNOWN);
static_assert(static_cast<uint32_t>(Feature::Active) == NEKO_NV_CC_ACTIVE);

extern "C" void neko_nv_cc_native_report(NekoNvCcReport* out) {
    if (!out) return;
    Report r = inspect();
    *out = {static_cast<uint32_t>(r.vendor), static_cast<uint32_t>(r.hypervisor),
            r.max_basic_leaf, r.max_extended_leaf, r.amd_capabilities,
            static_cast<uint32_t>(r.guest_memory), static_cast<uint32_t>(r.memory_encryption),
            static_cast<uint32_t>(r.sev_snp), static_cast<uint32_t>(r.snp_vtom),
            static_cast<uint32_t>(r.tdx), permits_nonconfidential_config(r) ? 1u : 0u};
}

extern "C" int neko_nv_cc_native_check() {
    return classifier_check();
}
