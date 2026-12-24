// Native firmware observations. Unknown is distinct from a verified negative.
#pragma once
#include <neko/types.hpp>

namespace neko::vmm { struct MemoryRange; }
namespace neko::system_facts {
enum class Fact : uint32_t { Unknown = 0, No = 1, Yes = 2 };
Fact low_power_s0();
bool acpi_inventory_complete();
Fact notebook_chassis();
// Called once before bootloader memory reclaim; entry points are physical
// addresses under the requested Limine base revision 3.
void capture_chassis(uint64_t entry32, uint64_t entry64, uint64_t hhdm,
                     const vmm::MemoryRange* ranges, size_t count);
Fact parse_fadt(const uint8_t* table, uint32_t size);
bool parser_selftest();
}
