// Immutable firmware MCFG snapshot for trusted kernel consumers only.
// No physical pointer, direct ECAM access, device ownership or AML execution.
#pragma once
#include <neko/types.hpp>

namespace neko::acpi_mcfg {
constexpr uint32_t kBytes = 60; // one 44-byte MCFG header and 16-byte allocation
enum class State : uint8_t { Unknown, Absent, Invalid, UnsupportedLayout, Ready };
struct Table { uint8_t bytes[kBytes]; };
// Only Ready supports the exact current conservative single-window vendor
// parser contract. Other layouts may still be usable by native PCI itself.
State state();
bool copy(Table& out); // failed copy leaves out unchanged; actual kernel storage
bool selftest();
}
