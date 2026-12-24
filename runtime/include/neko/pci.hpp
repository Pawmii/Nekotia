// PCI / PCIe devices (arch/x86_64/pci.cpp; empty in host mode).
//
// The configuration space is reached through ECAM (memory-mapped, from the ACPI MCFG table) or, when
// the firmware has no MCFG, through the legacy ports 0xCF8/0xCFC (first 256 bytes only). Buses are
// scanned once at boot, recursively through PCI-to-PCI bridges; drivers then look devices up by
// vendor/device id or by class and talk to them through the index of the table.
#pragma once

#include <neko/types.hpp>

namespace neko::pci {

enum BarFlags : uint8_t {
    kBarIo = 1,            // I/O ports instead of memory
    kBar64 = 2,            // 64-bit memory BAR (uses the next slot too)
    kBarPrefetchable = 4,
};

// Field names match sdk/Nekotia.Sdk/Hal/Pci.cs.
struct Device {
    uint16_t segment;
    uint8_t bus, device, function;
    uint8_t header_type;  // 0 device, 1 PCI-to-PCI bridge, 2 CardBus bridge
    uint16_t vendor_id, device_id;
    uint8_t class_code, subclass, prog_if, revision;
    uint16_t subsystem_vendor, subsystem_id;
    uint8_t irq_line, irq_pin;  // legacy INTx routing set by the firmware (pin 0 = none)
    uint64_t bar_address[6];    // physical address or I/O port; 0 = unused
    uint64_t bar_size[6];
    uint8_t bar_flags[6];
};

constexpr uint32_t kMaxDevices = 64;

// Configuration space access mechanisms, filled from the MCFG before init().
void add_ecam(uint64_t phys, uint16_t segment, uint8_t start_bus, uint8_t end_bus);
// Read-only exact comparison against the accepted boot ECAM descriptor.
// This does not access PCI or grant ownership; only the single-window
// native MCFG copy profile needs it.
bool matches_single_boot_ecam(uint64_t phys, uint16_t segment, uint8_t start_bus, uint8_t end_bus);
void init();  // scans every bus (needs the VMM for ECAM)

bool uses_ecam();
uint32_t count();
// False when enumeration was incomplete or cannot establish all described roots.
bool inventory_complete();
bool info(uint32_t index, Device& out);
const Device* get(uint32_t index);  // nullptr past the end

// Index of the next matching device at or after `start`, or -1. 0xFFFF / 0xFF match anything.
int32_t find(uint16_t vendor_id, uint16_t device_id, uint32_t start = 0);
int32_t find_class(uint8_t class_code, uint8_t subclass, uint32_t start = 0);

// Configuration space of an enumerated function. ECAM is per segment/bus, not global.
uint32_t config_size(uint32_t index);  // 4096 PCIe+ECAM, 256 conventional/legacy, 0 if unavailable
enum class ConfigResult : uint8_t { Ok, InvalidDevice, InvalidArgument, Unsupported, Gone, IoError, Reserved };
// No address masking, truncation or wide read/modify/write for sub-dword access.
// Verify the cached vendor/device ID against the live function before each access.
ConfigResult config_read(uint32_t index, uint32_t offset, uint32_t width, uint32_t& value);
ConfigResult config_write(uint32_t index, uint32_t offset, uint32_t width, uint32_t value);

// Bounded read-only evidence of one enumerated endpoint's actual boot-recursed
// PCI ancestors. Single verified segment-zero/root-zero profile only. Neither
// this evidence nor a successful read conveys firmware-wide inventory
// completeness, hardware ownership, a BDF handle, or permission to write.
constexpr uint8_t kNoRouteDevice = 0xff;
struct UpstreamRoute {
    uint8_t host, root_port, other_root_port, bridge_count, root_pcie_cap, first_pcie_cap;
    uint8_t bridges[kMaxDevices]; // immediate upstream first
};
enum class RouteResult : uint8_t { Ok, Unavailable, InvalidDevice, Conflict, Stale, Unsupported, InvalidArgument, Unrelated, IoError };
// Outputs are unchanged on every failure. Related reads are limited to the
// verified host/ancestor, conventional header and bounded common PCIe fields.
RouteResult resolve_upstream(uint32_t endpoint, UpstreamRoute& out);
RouteResult read_upstream(uint32_t endpoint, uint32_t ancestor, uint32_t offset, uint32_t width, uint32_t& out);
// Pure bounded graph/capability checks, independent of actual PCI hardware.
bool upstream_route_selftest();

// Cooperative software reservations among native signed kernel drivers.
// LegacyProbe reserves an attempted probe (including partial initialization),
// NOT a successfully attached/quiescent device. Preattach protects a checked
// headless, quiescent function from legacy mutation. Neither grants DMA or
// hardware ownership, and Preattach grants no configuration or MMIO writes.
enum class ReservationPurpose : uint8_t { None, LegacyProbe, Preattach };
enum class ReservationResult : uint8_t {
    None, Reserved, InvalidDevice, Busy, ActiveDisplay, UnknownDisplay,
    ActiveDma, ActiveInterrupt, InvalidConfig, ResourceConflict, Exhausted, Stale
};
ReservationResult reserve(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t& token);
ReservationPurpose reservation_purpose(uint32_t index);
bool reservation_current(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t token);
bool release_reservation(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t token);

// Configuration registers of device `index` (offsets must be aligned to the access size).
uint32_t read32(uint32_t index, uint16_t offset);
uint16_t read16(uint32_t index, uint16_t offset);
uint8_t read8(uint32_t index, uint16_t offset);
void write32(uint32_t index, uint16_t offset, uint32_t value);
void write16(uint32_t index, uint16_t offset, uint16_t value);

// Command register: memory / I/O decoding and bus mastering (DMA).
void enable(uint32_t index, bool memory, bool io, bool bus_master);
// Offset of capability `id` in the capability list (0x05 MSI, 0x10 PCIe, 0x11 MSI-X, 0x09 vendor), 0 if absent.
uint8_t find_capability(uint32_t index, uint8_t id, uint8_t after = 0);
// Maps memory BAR `bar` uncached and returns its virtual address (nullptr for I/O or empty BARs).
void* map_bar(uint32_t index, uint32_t bar);

// Message-signalled interrupts (vectors from irq::allocate_msi). Both turn legacy INTx off.
// MSI-X: enables the table with every entry masked; returns its size (0 = no MSI-X).
uint32_t msix_enable(uint32_t index);
bool msix_route(uint32_t index, uint32_t entry, uint8_t vector);  // points `entry` at `vector` and unmasks it
bool msi_enable(uint32_t index, uint8_t vector);                  // plain MSI, one vector

}  // namespace neko::pci
