#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#include "pci_route_os.h"

using namespace neko;
namespace {
using R = pci::RouteResult;
constexpr uint32_t kSentinel = 0xa15cba94u;

int unavailable(uint64_t profile) {
    term::write("[nvidia] native PCI upstream route unavailable; no chipset, ECAM or device ownership inferred\n");
    return profile ? -1 : 0;
}

bool id_read(uint32_t endpoint, uint32_t index) {
    const auto* d = pci::get(index);
    uint32_t id = kSentinel;
    return d && pci::read_upstream(endpoint, index, 0, 4, id) == R::Ok &&
           id == (uint32_t(d->device_id) << 16 | d->vendor_id);
}
}

extern "C" int neko_nv_pci_route_check(uint64_t profile) {
    if (!sysinfo::integration_test_requested() || profile > 1 || !pci::upstream_route_selftest()) return -1;
    uint32_t endpoint = pci::kMaxDevices;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (!d || d->vendor_id != 0x1b36 || d->device_id != 0x0005) continue;
        if (endpoint != pci::kMaxDevices || d->header_type || d->class_code != 0 || d->subclass != 0xff)
            return unavailable(profile);
        endpoint = i;
    }
    if (endpoint == pci::kMaxDevices) return unavailable(profile);
    pci::UpstreamRoute route{};
    route.host = 0x7b;
    route.bridge_count = 0x7c;
    if (pci::resolve_upstream(pci::count(), route) != R::InvalidDevice ||
        route.host != 0x7b || route.bridge_count != 0x7c) return -1;
    if (pci::resolve_upstream(endpoint, route) != R::Ok) {
        if (route.host != 0x7b || route.bridge_count != 0x7c) return -1;
        return unavailable(profile);
    }
    const auto* host = pci::get(route.host);
    const auto* child = pci::get(endpoint);
    if (!host || !child || host->class_code != 6 || host->subclass || host->header_type ||
        !id_read(endpoint, route.host)) return -1;
    uint32_t value = kSentinel;
    if (pci::read_upstream(endpoint, route.host, 8, 4, value) != R::Ok || (value >> 16) != 0x0600u)
        return -1;
    value = kSentinel;
    // Endpoint/foreign/invalid/range requests are not authorized ancestor reads.
    if (pci::read_upstream(endpoint, endpoint, 0, 4, value) != R::Unrelated || value != kSentinel ||
        pci::read_upstream(endpoint, pci::count(), 0, 4, value) != R::InvalidDevice || value != kSentinel ||
        pci::read_upstream(endpoint, route.host, 1, 2, value) != R::InvalidArgument || value != kSentinel ||
        pci::read_upstream(endpoint, route.host, 0x100, 4, value) != R::Unsupported || value != kSentinel)
        return -1;
    // A live unrelated function or PCIe root port is explicitly not part of
    // the proved relationship. No arbitrary BDF or read offset is accepted.
    if (route.other_root_port != pci::kNoRouteDevice &&
        (pci::read_upstream(endpoint, route.other_root_port, 0, 4, value) != R::Unrelated || value != kSentinel))
        return -1;
    uint8_t next_bus = child->bus;
    for (uint32_t n = 0; n < route.bridge_count; ++n) {
        const uint32_t i = route.bridges[n];
        const auto* bridge = pci::get(i);
        uint32_t buses = kSentinel;
        if (!bridge || bridge->header_type != 1 || bridge->class_code != 6 || bridge->subclass != 4 ||
            !id_read(endpoint, i) || pci::read_upstream(endpoint, i, 0x18, 4, buses) != R::Ok ||
            uint8_t(buses) != bridge->bus || uint8_t(buses >> 8) != next_bus || uint8_t(buses >> 16) < child->bus)
            return -1;
        next_bus = bridge->bus;
    }
    if (next_bus != host->bus) return -1;
    if (!route.bridge_count) {
        if (route.root_port != pci::kNoRouteDevice || route.root_pcie_cap) return -1;
        if (profile) return -1;
        term::write("[nvidia] actual flat PCI fixture host route verified; no upstream PCIe port claimed\n");
        return 1;
    }
    if (route.root_port == pci::kNoRouteDevice) return unavailable(profile);
    uint32_t flags = 0;
    if (route.root_port != route.bridges[route.bridge_count - 1] || !route.root_pcie_cap ||
        pci::read_upstream(endpoint, route.root_port, uint32_t(route.root_pcie_cap) + 2, 2, flags) != R::Ok ||
        ((flags >> 4) & 15) != 4) return -1;
    // Dedicated nested Q35 fixture: an actual PCIe root port, downstream
    // PCIe-to-PCI bridge, and distinct unrelated root port are required.
    if (profile && (route.bridge_count != 2 || route.other_root_port == pci::kNoRouteDevice ||
        !route.first_pcie_cap || pci::read_upstream(endpoint, route.bridges[0], uint32_t(route.first_pcie_cap) + 2, 2, flags) != R::Ok ||
        ((flags >> 4) & 15) != 7)) return -1;
    term::write("[nvidia] actual PCIe ancestor route and read-only host/bridge provenance verified; foreign reads rejected\n");
    return 2;
}
