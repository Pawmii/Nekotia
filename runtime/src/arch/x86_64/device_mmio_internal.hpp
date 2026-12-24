// Private native kernel MMIO ownership/provenance boundary. This header is
// not a signed-module or userspace mapping interface.
#pragma once

#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
#include <neko/types.hpp>

struct limine_memmap_response;
namespace neko::device_mmio {
// Capture original boot evidence while its storage is still live. No
// mappings, claims, device access or allocation from this function.
void capture_boot_inventory(const limine_memmap_response* map);
// boot.cpp alone calls this for exact 'test owned-mmio-test' tokens. It
// also requires the actual ordinary TCG CPU view, never physical/KVM.
void enable_fixture_profile();
bool fixture_profile_authorized();
// Boot-only test, after drivers/display initialization and before userspace.
// Failure exits the dedicated test VM; it is never called by a normal image.
void run_fixture_profile();
}

// Lower boundary: the owning service above resolves the actual PCI BAR and
// obtains a separate monotonically identified aperture lease first. No public
// raw-physical map, module export, or user interface is provided. All calls
// serialize with native page-table changes; the owner stays held until all
// mappings and acknowledged TLB invalidations are complete.
namespace neko::vmm::owned_mmio {
enum class Access : uint8_t { ReadOnly, ReadWrite };
enum class Result : uint8_t { Ok, Denied, Quarantined };
Result acquire(uint64_t owner, uint64_t physical, uint64_t bytes);
Result map(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t& virtual_base);
bool valid(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t virtual_base);
Result unmap(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t virtual_base);
bool release(uint64_t owner);
}

namespace neko::pci {
// Only the isolated compile-/boot-gated TCG fixture may use these helpers.
// They do not change the ordinary PCI inventory-completeness fact. No BAR
// size probing, configuration writes, interrupt setup or memory decoding.
bool fixture_verify_pci_inventory();
struct FixtureBarFact {
    uint32_t index, command;
    uint64_t base, bytes;
};
bool fixture_bar_fact(uint32_t index, FixtureBarFact& out);
}
#endif
