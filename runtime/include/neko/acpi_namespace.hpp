#pragma once
#include <neko/types.hpp>

namespace neko::acpi_namespace {
// Namespace-service availability and physical rechargeable battery-slot
// knowledge are distinct. Static ACPI SDT inventory does not establish AML
// availability or the absence of a battery slot.
enum class Service : uint32_t { Unknown = 0, Unavailable = 1, Ready = 2 };
enum class RechargeableSlot : uint32_t { Unknown = 0, Absent = 1, Present = 2 };
struct Report { Service service; RechargeableSlot slot; };
Report report();
}
