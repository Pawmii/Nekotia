// Read-only firmware report for the real PCI adapter and explicit guest
// diagnostic fixture. Neither report authorizes any DMA mapping.
#include <neko/runtime.hpp>
#include <neko/dma_topology.hpp>
#include "pci.h"
#include "dma_topology.h"

using namespace neko;
namespace {
using namespace dma_topology;

const char* firmware_label(const FirmwareInfo& f) {
    switch (f.state) {
        case FirmwareState::Unknown: return "unknown (incomplete ACPI inventory)";
        case FirmwareState::Absent: return "verified no DMAR/IVRS table";
        case FirmwareState::Invalid: return "invalid remapping firmware table";
        case FirmwareState::Conflict: return "conflicting DMAR and IVRS";
        case FirmwareState::Valid:
            if (f.source == Source::IntelDmar) return "Intel DMAR present";
            if (f.source == Source::AmdIvrs) return "AMD IVRS present";
            return "unknown firmware table";
    }
    return "unknown";
}

void copy_report(const Report& report, NekoNvDmaTopologyReport& out) {
    out = {};
    out.source = uint32_t(report.firmware.source);
    out.firmware_state = uint32_t(report.firmware.state);
    out.match = uint32_t(report.match);
    out.scope = uint32_t(report.scope);
    out.host_address_bits = report.firmware.host_address_bits;
    out.unit_count = report.firmware.unit_count;
    out.matching_units = report.matching_units;
    out.segment = report.segment;
    out.requester = report.requester;
    out.incomplete = report.firmware.incomplete;
    out.reserved_constraints = report.reserved_constraints;
    out.constraints_unknown = report.constraints_unknown;
}
} // namespace

extern "C" int neko_nv_dma_topology_for_adapter(uint32_t index, const void* borrowed_handle,
                                                NekoNvDmaTopologyReport* out) {
    if (!out) return 0;
    *out = {};
    const auto* d = pci::get(index);
    if (!d || !borrowed_handle ||
        neko_nv_pci_open(d->segment, d->bus, d->device, d->function, nullptr, nullptr) != borrowed_handle)
        return 0;
    auto report = dma_topology::query(index);
    if (report.match == dma_topology::Match::InvalidDevice) return 0;
    copy_report(report, *out);
    return 1;
}

extern "C" int neko_nv_dma_topology_check(int profile) {
    using namespace dma_topology;
    if (profile < 0 || profile > 2 || !selftest()) return 0;
    auto f = firmware();
    term::write("[nvidia] DMA firmware topology: ");
    term::write(firmware_label(f));
    if (f.incomplete) term::write(" (incomplete)");
    term::write("; no DMA domain or grant\n");
    if (query(pci::count()).match != Match::InvalidDevice) return 0;
    if (profile == 0) {
        // Measure only; any absent/unknown/invalid value is legitimate and
        // fail-closed. If an actual NVIDIA adapter exists, report its scope too.
        for (uint32_t i = 0; i < pci::count(); ++i) {
            const auto* d = pci::get(i);
            if (d->vendor_id != 0x10de ||
                !neko_nv_pci_open(d->segment, d->bus, d->device, d->function, nullptr, nullptr)) continue;
            auto r = query(i);
            term::write("[nvidia] adapter firmware scope: ");
            const char* scope = r.match == Match::Described ? "described" :
                                r.match == Match::NotDescribed ? "not described" :
                                r.match == Match::Ambiguous ? "ambiguous" : "unknown";
            term::write(scope);
            if (r.reserved_constraints || r.constraints_unknown) term::write(" (constraints require review)");
            term::write("; DMA remains ungranted\n");
        }
        return 1;
    }
    if (profile == 2) return f.state == FirmwareState::Absent && f.source == Source::None && !f.incomplete;
    if (f.state != FirmwareState::Valid || f.source != Source::IntelDmar || f.incomplete || !f.unit_count) return 0;
    // QEMU-only positive assertion: actual pci-testdev function is described by
    // a unique firmware DRHD endpoint, bridge, or segment scope. No fake GPU.
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d->vendor_id != 0x1b36 || d->device_id != 0x0005) continue;
        auto r = query(i);
        if (r.match != Match::Described || r.matching_units != 1 || r.segment != d->segment ||
            r.requester != uint16_t(uint16_t(d->bus) << 8 | d->device << 3 | d->function)) return 0;
        term::write("[nvidia] Intel DMAR uniquely describes PCI test fixture; DMA remains ungranted\n");
        return 1;
    }
    return 0;
}
