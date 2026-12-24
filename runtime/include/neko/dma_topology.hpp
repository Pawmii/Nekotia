#pragma once
#include <neko/types.hpp>

namespace neko::dma_topology {

// A firmware inventory, NOT the current IOMMU enable state, a DMA domain,
// an address translation, or permission for any bus master to access memory.
enum class Source : uint8_t { None, IntelDmar, AmdIvrs, Conflicting };
enum class FirmwareState : uint8_t { Unknown, Absent, Valid, Invalid, Conflict };
enum class Match : uint8_t { Unknown, Described, NotDescribed, Ambiguous, InvalidDevice };
enum class Scope : uint8_t { None, Endpoint, Bridge, SegmentDefault, RequesterRange };

struct FirmwareInfo {
    Source source;
    FirmwareState state;
    uint8_t host_address_bits; // firmware-reported system width, not device DMA width
    uint16_t unit_count;        // firmware descriptions; IVHD revisions may repeat
    bool incomplete;
};

struct Report {
    FirmwareInfo firmware;
    Match match;
    Scope scope;
    uint16_t segment;
    uint16_t requester; // bus/device/function encoded as PCI requester ID
    uint16_t matching_units;
    bool reserved_constraints; // firmware describes reserved memory applicable to this function
    bool constraints_unknown;  // unresolved, malformed or unsupported constraint information
};

#if NEKO_HOSTED
inline FirmwareInfo firmware() { return {}; }
inline Report query(uint32_t) { return {}; }
inline bool selftest() { return false; } // firmware parser not linked in hosted runtime
#else
FirmwareInfo firmware();
Report query(uint32_t pci_index);
bool selftest(); // pure bounded parser and malformed fixture tests; no IOMMU access
#endif

} // namespace neko::dma_topology
