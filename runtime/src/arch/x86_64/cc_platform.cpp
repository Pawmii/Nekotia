#include <neko/cc_platform.hpp>
#include <neko/cpu.hpp>
#include <neko/memory.hpp>

namespace neko::cc_platform {
namespace {

struct Registers {
    uint32_t a, b, c, d;
};

Registers cpuid(uint32_t leaf, uint32_t subleaf = 0) {
    Registers r{};
    __asm__ volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d)
                     : "a"(leaf), "c"(subleaf));
    return r;
}

struct Evidence {
    Vendor vendor;
    Hypervisor hypervisor;
    uint32_t basic, extended, amd_caps;
    bool valid, amd_leaf, tdx_signature;
};

constexpr uint32_t kAmdSme = 1u << 0;
constexpr uint32_t kAmdSev = 1u << 1;
constexpr uint32_t kAmdSevEs = 1u << 3;
constexpr uint32_t kAmdSnp = 1u << 4;
constexpr uint32_t kAmdGuestCaps = kAmdSev | kAmdSevEs | kAmdSnp;

bool known_ordinary_context(Hypervisor h) {
    return h == Hypervisor::None || h == Hypervisor::Kvm || h == Hypervisor::Tcg;
}

Report classify(const Evidence& e) {
    Report r{};
    r.vendor = e.vendor;
    r.hypervisor = e.hypervisor;
    r.max_basic_leaf = e.basic;
    r.max_extended_leaf = e.extended;
    r.amd_capabilities = e.amd_caps;
    if (!e.valid || e.vendor == Vendor::Unknown) return r;

    // Intel TDX guest identity: CPUID.21H subleaf 0 vendor signature in
    // EBX/EDX/ECX. This reports the guest architecture itself, not host TDX
    // capability. A conflicting signature is not a usable detection result.
    if (e.tdx_signature) {
        if (e.vendor != Vendor::Intel || e.basic < 0x21) return r;
        r.guest_memory = r.memory_encryption = r.tdx = Feature::Active;
        r.sev_snp = Feature::NotExposed;
        r.snp_vtom = known_ordinary_context(e.hypervisor) ?
                     Feature::NotExposed : Feature::Unknown;
        return r;
    }

    // Linux's NVIDIA wrapper gets vTOM from the Hyper-V isolation service,
    // not the CPU capability bits. No equivalent native isolation report
    // exists here; a Hyper-V or unrecognized hypervisor remains unknown.
    bool ordinary = known_ordinary_context(e.hypervisor);
    r.snp_vtom = ordinary ? Feature::NotExposed : Feature::Unknown;

    if (e.vendor == Vendor::Intel) {
        r.tdx = e.basic >= 0x21 ? Feature::Inactive : Feature::NotExposed;
        r.sev_snp = Feature::NotExposed;
        if (ordinary)
            r.guest_memory = r.memory_encryption = Feature::NotExposed;
        return r;
    }

    // Pinned NVIDIA nv_is_sme_supported/cpuInfo SEV capability checks use
    // CPUID.8000001FH. Capabilities do not establish activation, which needs
    // the actual OS confidential-platform state (or a safe MSR service,
    // currently unavailable). Never treat exposed capability as inactive.
    if (e.amd_leaf != (e.extended >= 0x8000001f)) return r;
    r.tdx = Feature::NotExposed;
    bool memory_cap = (e.amd_caps & (kAmdSme | kAmdGuestCaps)) != 0;
    bool guest_cap = (e.amd_caps & kAmdGuestCaps) != 0;
    bool snp_cap = (e.amd_caps & kAmdSnp) != 0;
    r.memory_encryption = memory_cap ? Feature::SupportedUnknown :
        ordinary ? Feature::NotExposed : Feature::Unknown;
    r.guest_memory = guest_cap ? Feature::SupportedUnknown :
        ordinary ? Feature::NotExposed : Feature::Unknown;
    r.sev_snp = snp_cap ? Feature::SupportedUnknown :
        ordinary ? Feature::NotExposed : Feature::Unknown;
    return r;
}

bool absent(Feature f) { return f == Feature::NotExposed || f == Feature::Inactive; }

Evidence capture() {
    // A CPU feature report is small and read-only. Do not accidentally mix
    // CPUID leaves from different processors due to preemption.
    cpu::InterruptGuard guard;
    Evidence e{};
    Registers basic = cpuid(0);
    e.basic = basic.a;
    char vendor[12];
    mem::copy(vendor, &basic.b, 4);
    mem::copy(vendor + 4, &basic.d, 4);
    mem::copy(vendor + 8, &basic.c, 4);
    if (!mem::compare(vendor, "GenuineIntel", 12)) e.vendor = Vendor::Intel;
    else if (!mem::compare(vendor, "AuthenticAMD", 12)) e.vendor = Vendor::Amd;

    if (e.basic < 1 || e.basic >= 0x40000000u || e.vendor == Vendor::Unknown)
        return e;
    Registers extended = cpuid(0x80000000u);
    e.extended = extended.a;
    if (e.extended < 0x80000001u || e.extended >= 0xc0000000u) return e;
    e.valid = true;
    Registers features = cpuid(1);
    if (!(features.c & (1u << 31))) {
        e.hypervisor = Hypervisor::None;
    } else {
        Registers hv = cpuid(0x40000000u);
        char signature[12];
        mem::copy(signature, &hv.b, 4);
        mem::copy(signature + 4, &hv.c, 4);
        mem::copy(signature + 8, &hv.d, 4);
        if (hv.a < 0x40000000u || hv.a >= 0x40010000u) e.hypervisor = Hypervisor::Unknown;
        else if (!mem::compare(signature, "KVMKVMKVM", 9) &&
                 !signature[9] && !signature[10] && !signature[11])
            e.hypervisor = Hypervisor::Kvm;
        else if (!mem::compare(signature, "TCGTCGTCGTCG", 12)) e.hypervisor = Hypervisor::Tcg;
        else if (!mem::compare(signature, "Microsoft Hv", 12)) e.hypervisor = Hypervisor::HyperV;
        else e.hypervisor = Hypervisor::Other;
    }
    if (e.basic >= 0x21) {
        Registers tdx = cpuid(0x21);
        e.tdx_signature = tdx.b == 0x65746e49u && tdx.d == 0x5844546cu &&
                          tdx.c == 0x20202020u;
    }
    if (e.vendor == Vendor::Amd && e.extended >= 0x8000001fu) {
        e.amd_leaf = true;
        e.amd_caps = cpuid(0x8000001fu).a;
    }
    return e;
}

} // namespace

Report inspect() { return classify(capture()); }

bool permits_nonconfidential_config(const Report& r) {
    return r.vendor != Vendor::Unknown && known_ordinary_context(r.hypervisor) &&
           absent(r.guest_memory) && absent(r.memory_encryption) &&
           absent(r.sev_snp) && absent(r.snp_vtom) && absent(r.tdx);
}

bool classifier_check() {
    // Ordinary CPU view, AMD with no exposed encryption capabilities.
    Evidence e{Vendor::Amd, Hypervisor::Tcg, 0x0du, 0x80000008u, 0, true, false, false};
    Report r = classify(e);
    if (!permits_nonconfidential_config(r) || r.memory_encryption != Feature::NotExposed ||
        r.guest_memory != Feature::NotExposed || r.sev_snp != Feature::NotExposed)
        return false;
    // Capability alone cannot prove active OR inactive.
    e.extended = 0x8000001fu;
    e.amd_leaf = true;
    e.amd_caps = kAmdSme;
    r = classify(e);
    if (permits_nonconfidential_config(r) || r.memory_encryption != Feature::SupportedUnknown ||
        r.guest_memory != Feature::NotExposed)
        return false;
    e.amd_caps = kAmdSme | kAmdGuestCaps;
    r = classify(e);
    if (permits_nonconfidential_config(r) || r.guest_memory != Feature::SupportedUnknown ||
        r.sev_snp != Feature::SupportedUnknown)
        return false;
    e.amd_caps = 0;
    e.hypervisor = Hypervisor::HyperV;
    r = classify(e);
    if (permits_nonconfidential_config(r) || r.snp_vtom != Feature::Unknown ||
        r.guest_memory != Feature::Unknown)
        return false;
    // Intel without the guest signature, then a documented TDX guest.
    e = {Vendor::Intel, Hypervisor::None, 0x21, 0x80000008u, 0, true, false, false};
    r = classify(e);
    if (!permits_nonconfidential_config(r) || r.tdx != Feature::Inactive) return false;
    e.tdx_signature = true;
    r = classify(e);
    if (permits_nonconfidential_config(r) || r.tdx != Feature::Active ||
        r.guest_memory != Feature::Active || r.memory_encryption != Feature::Active)
        return false;
    // Unknown vendor/hypervisor and inconsistent reports must never publish.
    e.tdx_signature = false;
    e.hypervisor = Hypervisor::Other;
    if (permits_nonconfidential_config(classify(e))) return false;
    e.vendor = Vendor::Unknown;
    if (permits_nonconfidential_config(classify(e))) return false;
    e.vendor = Vendor::Amd; e.tdx_signature = true;
    e.hypervisor = Hypervisor::None;
    if (permits_nonconfidential_config(classify(e))) return false;
    return true;
}

} // namespace neko::cc_platform
