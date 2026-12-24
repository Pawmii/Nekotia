#pragma once
#include <neko/types.hpp>
namespace neko::deadline::arch {
// Only the bounded, checksum-validated ACPI root inventory may publish this.
struct HpetDescription { uint64_t phys; uint32_t block_id; uint16_t min_tick; bool present; };
bool parse_hpet(const uint8_t* bytes, uint32_t length, HpetDescription& out);
void publish_hpet(HpetDescription description, bool complete);
HpetDescription hpet_description();
bool inventory_complete();
// TCG-only boot integration. Boot proves HPET page is not RAM/modules/ACPI
// storage/framebuffer or existing mapping. No actual GPU timer involvement.
enum class Profile : uint8_t { Present, NoFsb, Absent };
bool selftest(Profile profile, uint64_t hhdm, bool aperture_unclaimed);
}
