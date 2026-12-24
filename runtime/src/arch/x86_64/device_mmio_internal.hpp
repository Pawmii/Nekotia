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
