#pragma once
#include <neko/types.hpp>

namespace neko::cc_platform {

// Evidence from the currently executing CPU/guest view, not an assertion
// about physical host encryption or device memory-domain safety.
enum class Vendor : uint32_t { Unknown, Intel, Amd };
enum class Hypervisor : uint32_t { Unknown, None, Kvm, Tcg, HyperV, Other };
enum class Feature : uint32_t {
    Unknown,
    NotExposed,       // not present/applicable in the reported architecture
    Inactive,         // documented guest identification reports no active feature
    SupportedUnknown, // capability exists; activation cannot be determined safely
    Active
};

struct Report {
    Vendor vendor;
    Hypervisor hypervisor;
    uint32_t max_basic_leaf, max_extended_leaf, amd_capabilities;
    Feature guest_memory, memory_encryption, sev_snp, snp_vtom, tdx;
};

// CPUID only, captured on one CPU with interrupts temporarily masked to keep
// the report coherent. No MSR access, feature controls or confidential data.
Report inspect();
// True only for a report with every relevant guest/memory feature positively
// absent from the current CPU view or architecturally inactive.
bool permits_nonconfidential_config(const Report& report);
// Pure classifier boundary fixtures; not simulated active hardware support.
bool classifier_check();

} // namespace neko::cc_platform
