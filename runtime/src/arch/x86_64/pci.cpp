// PCI enumeration: ECAM (ACPI MCFG) or the legacy 0xCF8/0xCFC ports, a recursive bus scan through
// bridges, BAR decoding with size probing, and configuration-space helpers for drivers.
#include <neko/pci.hpp>
#include <neko/runtime.hpp>
#include "device_mmio_internal.hpp"
#include "pci_route_internal.hpp"

namespace neko::pci {
namespace {

struct Ecam {
    uint64_t phys;
    uint16_t segment;
    uint8_t start_bus, end_bus;
};

Ecam g_ecam[4];
uint32_t g_ecam_count = 0;
Device g_devices[kMaxDevices];
uint16_t g_config_sizes[kMaxDevices];
uint32_t g_count = 0;
bool g_scanned_buses[256];
bool g_ecam_inventory_valid=true, g_inventory_valid=false;
route_internal::Graph g_route_graph{};
bool g_route_boot_valid = false;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
// Dedicated test-only evidence of the reachable enumeration *before* the
// conservative ordinary completeness gate rejects uncovered MCFG buses.
// Remember each restored raw BAR to catch a later legacy reassignment.
bool g_fixture_reachable_valid = false;
uint32_t g_fixture_boot_bars[kMaxDevices][6]{};
#endif
sync::SpinLock g_legacy_lock;  // 0xCF8 address + 0xCFC data must not interleave
struct Reservation {
    const void* owner;
    uint64_t token;
    ReservationPurpose purpose;
};
Reservation g_reservations[kMaxDevices]{};
sync::SpinLock g_reservation_lock;
uint64_t g_next_token = 1; // never reuse an exact generation, including after module reload

bool protected_preattach(uint32_t index) {
    return index < g_count && g_reservations[index].purpose == ReservationPurpose::Preattach;
}

// ECAM is associated with a segment and bus range. Do not fall back to port I/O
// if that segment/bus has ECAM but mapping the function fails.
const Ecam* ecam_for(uint16_t seg, uint8_t bus) {
    for (uint32_t i = 0; i < g_ecam_count; ++i) {
        const Ecam& e = g_ecam[i];
        if (e.segment == seg && bus >= e.start_bus && bus <= e.end_bus) return &e;
    }
    return nullptr;
}

volatile uint8_t* ecam_address(const Ecam& e, uint8_t bus, uint8_t dev, uint8_t fn) {
    uint64_t phys = e.phys + (uint64_t(bus - e.start_bus) << 20) + (uint64_t(dev) << 15) + (uint64_t(fn) << 12);
    auto* base = static_cast<volatile uint8_t*>(vmm::map_mmio(phys, 4096));
    // map_mmio returns the expected virtual address even on a failed page-table
    // allocation, so confirm that the function really is mapped before access.
    return base && vmm::translate(reinterpret_cast<uint64_t>(base)) == phys ? base : nullptr;
}

bool valid_range(uint32_t offset, uint32_t width, uint32_t limit) {
    return (width == 1 || width == 2 || width == 4) && width <= limit &&
           !(offset & (width - 1)) && offset <= limit - width;
}

uint32_t legacy_address(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t off) {
    return 0x80000000u | (uint32_t(bus) << 16) | (uint32_t(dev) << 11) | (uint32_t(fn) << 8) | (off & 0xFC);
}

bool raw_read(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn,
              uint32_t off, uint32_t width, uint32_t& value) {
    if (dev >= 32 || fn >= 8) return false;
    if (const Ecam* e = ecam_for(seg, bus)) {
        if (!valid_range(off, width, 4096)) return false;
        volatile uint8_t* base = ecam_address(*e, bus, dev, fn);
        if (!base) return false;
        if (width == 1) value = base[off];
        else if (width == 2) value = *reinterpret_cast<volatile uint16_t*>(base + off);
        else value = *reinterpret_cast<volatile uint32_t*>(base + off);
        return true;
    }
    if (seg != 0 || !valid_range(off, width, 256)) return false;
    sync::ScopedLock guard(g_legacy_lock);
    cpu::outl(0xCF8, legacy_address(bus, dev, fn, off));
    uint16_t port = uint16_t(0xCFC + (off & 3));
    if (width == 1) value = cpu::inb(port);
    else if (width == 2) value = cpu::inw(port);
    else value = cpu::inl(port);
    return true;
}

bool raw_write(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn,
               uint32_t off, uint32_t width, uint32_t value) {
    if (dev >= 32 || fn >= 8) return false;
    if (const Ecam* e = ecam_for(seg, bus)) {
        if (!valid_range(off, width, 4096)) return false;
        volatile uint8_t* base = ecam_address(*e, bus, dev, fn);
        if (!base) return false;
        if (width == 1) base[off] = uint8_t(value);
        else if (width == 2) *reinterpret_cast<volatile uint16_t*>(base + off) = uint16_t(value);
        else *reinterpret_cast<volatile uint32_t*>(base + off) = value;
        return true;
    }
    if (seg != 0 || !valid_range(off, width, 256)) return false;
    sync::ScopedLock guard(g_legacy_lock);
    cpu::outl(0xCF8, legacy_address(bus, dev, fn, off));
    uint16_t port = uint16_t(0xCFC + (off & 3));
    if (width == 1) cpu::outb(port, uint8_t(value));
    else if (width == 2) cpu::outw(port, uint16_t(value));
    else cpu::outl(port, value);
    return true;
}

uint32_t raw_read32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) {
    uint32_t value = 0xFFFFFFFF;
    raw_read(seg, bus, dev, fn, off, 4, value);
    return value;
}

void raw_write32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, uint32_t value) {
    raw_write(seg, bus, dev, fn, off, 4, value);
}

void probe_bars(Device& d) {
    uint32_t bars = d.header_type == 0 ? 6 : d.header_type == 1 ? 2 : 0;
    // Decoding off while the BARs hold all-ones, so the device does not answer random addresses.
    uint32_t command = 0;
    if (!raw_read(d.segment, d.bus, d.device, d.function, 0x04, 2, command)) return;
    // Command and W1C Status share a dword; never echo Status while modifying Command.
    if (!raw_write(d.segment, d.bus, d.device, d.function, 0x04, 2, command & ~0x3u)) return;
    for (uint32_t i = 0; i < bars; ++i) {
        uint16_t off = uint16_t(0x10 + i * 4);
        uint32_t original = raw_read32(d.segment, d.bus, d.device, d.function, off);
        raw_write32(d.segment, d.bus, d.device, d.function, off, 0xFFFFFFFF);
        uint32_t mask = raw_read32(d.segment, d.bus, d.device, d.function, off);
        raw_write32(d.segment, d.bus, d.device, d.function, off, original);
        if (mask == 0 || mask == 0xFFFFFFFF) continue;  // not implemented

        if (original & 1) {  // I/O
            d.bar_flags[i] = kBarIo;
            d.bar_address[i] = original & ~0x3u;
            d.bar_size[i] = uint16_t(~(mask & ~0x3u) + 1);
            continue;
        }
        uint64_t address = original & ~0xFu;
        uint64_t size_mask = 0xFFFFFFFF00000000ull | (mask & ~0xFu);
        uint8_t flags = (original & 0x8) ? kBarPrefetchable : 0;
        if (((original >> 1) & 3) == 2 && i + 1 < bars) {  // 64-bit: the next BAR holds the high half
            uint16_t hi = uint16_t(off + 4);
            uint32_t original_hi = raw_read32(d.segment, d.bus, d.device, d.function, hi);
            raw_write32(d.segment, d.bus, d.device, d.function, hi, 0xFFFFFFFF);
            uint32_t mask_hi = raw_read32(d.segment, d.bus, d.device, d.function, hi);
            raw_write32(d.segment, d.bus, d.device, d.function, hi, original_hi);
            address |= uint64_t(original_hi) << 32;
            size_mask = (uint64_t(mask_hi) << 32) | (mask & ~0xFu);
            flags |= kBar64;
        }
        d.bar_flags[i] = flags;
        d.bar_address[i] = address;
        d.bar_size[i] = ~size_mask + 1;
        if (flags & kBar64) ++i;
    }
    raw_write(d.segment, d.bus, d.device, d.function, 0x04, 2, command);
}

// Conservatively expose extended offsets only for a function advertising
// PCI Express capability with an available ECAM transport. Conventional PCI
// (including functions behind an ECAM-covered bridge) gets the 256-byte limit.
uint16_t detect_config_size(const Device& d) {
    if (!ecam_for(d.segment, d.bus)) return d.segment == 0 ? 256 : 0;
    if (d.header_type > 1) return 256;
    uint32_t status, at;
    if (!raw_read(d.segment, d.bus, d.device, d.function, 0x06, 2, status) || !(status & 0x10) ||
        !raw_read(d.segment, d.bus, d.device, d.function, 0x34, 1, at)) return 256;
    uint64_t seen = 0;
    while (at >= 0x40 && at <= 0xFC && !(at & 3)) {
        uint64_t mask = 1ull << (at / 4);
        if (seen & mask) break;
        seen |= mask;
        uint32_t hdr;
        if (!raw_read(d.segment, d.bus, d.device, d.function, at, 2, hdr)) break;
        if ((hdr & 0xFF) == 0x10) return 4096;
        at = hdr >> 8;
    }
    return 256;
}

// Enumeration may still provide useful devices after a transport failure,
// but it must not prove an absent device in that case.
uint32_t inventory_read32(uint16_t seg,uint8_t bus,uint8_t dev,uint8_t fn,uint16_t off) {
    uint32_t value=0xFFFFFFFFu;
    if (!raw_read(seg,bus,dev,fn,off,4,value)) g_inventory_valid=false;
    return value;
}

void scan_bus(uint16_t seg, uint8_t bus, uint8_t parent);

void scan_function(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn) {
    uint32_t id = inventory_read32(seg, bus, dev, fn, 0x00);
    if ((id & 0xFFFF) == 0xFFFF) return;
    uint32_t class_reg = inventory_read32(seg, bus, dev, fn, 0x08);
    uint32_t header = inventory_read32(seg, bus, dev, fn, 0x0C);
    uint8_t type = uint8_t((header >> 16) & 0x7F);
    if (class_reg==0xFFFFFFFFu || header==0xFFFFFFFFu || type>1) g_inventory_valid=false;

    uint8_t route_index = route_internal::kAbsent;
    if (g_count < kMaxDevices) {
        route_index = uint8_t(g_count);
        g_route_graph.header[route_index] = uint8_t(header >> 16);
        Device& d = g_devices[g_count++];
        mem::set(&d, 0, sizeof(d));
        d.segment = seg;
        d.bus = bus;
        d.device = dev;
        d.function = fn;
        d.header_type = type;
        d.vendor_id = uint16_t(id);
        d.device_id = uint16_t(id >> 16);
        d.revision = uint8_t(class_reg);
        d.prog_if = uint8_t(class_reg >> 8);
        d.subclass = uint8_t(class_reg >> 16);
        d.class_code = uint8_t(class_reg >> 24);
        if (type == 0) {
            uint32_t sub = inventory_read32(seg, bus, dev, fn, 0x2C);
            d.subsystem_vendor = uint16_t(sub);
            d.subsystem_id = uint16_t(sub >> 16);
        }
        uint32_t irq = inventory_read32(seg, bus, dev, fn, 0x3C);
        d.irq_line = uint8_t(irq);
        d.irq_pin = uint8_t(irq >> 8);
        g_config_sizes[g_count - 1] = detect_config_size(d);
        probe_bars(d);
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
        if (device_mmio::fixture_profile_authorized()) {
            uint32_t bars = type == 0 ? 6 : type == 1 ? 2 : 0;
            for (uint32_t bar = 0; bar < bars; ++bar)
                g_fixture_boot_bars[g_count - 1][bar] =
                    inventory_read32(seg, bus, dev, fn, uint16_t(0x10 + bar * 4));
        }
#endif
    } else g_inventory_valid=false; // device table truncated

    if (type == 1) {  // PCI-to-PCI bridge: its secondary bus
        uint32_t buses=inventory_read32(seg,bus,dev,fn,0x18);
        uint8_t primary=uint8_t(buses), secondary=uint8_t(buses>>8), subordinate=uint8_t(buses>>16);
        if (primary!=bus || !secondary || secondary==bus || subordinate<secondary) g_inventory_valid=false;
        if (route_index != route_internal::kAbsent) g_route_graph.window[route_index] = buses & 0xffffffu;
        if (secondary != 0 && secondary != bus) scan_bus(seg, secondary, route_index);
    }
}

void scan_bus(uint16_t seg, uint8_t bus, uint8_t parent) {
    if (!ecam_for(seg,bus)) g_inventory_valid=false;
    if (g_scanned_buses[bus]) { g_inventory_valid=false; return; }  // a misconfigured bridge must not loop forever
    g_scanned_buses[bus] = true;
    g_route_graph.parent[bus] = parent;
    for (uint8_t dev = 0; dev < 32; ++dev) {
        uint32_t id = inventory_read32(seg, bus, dev, 0, 0x00);
        if ((id & 0xFFFF) == 0xFFFF) continue;
        bool multi = (inventory_read32(seg, bus, dev, 0, 0x0C) >> 16) & 0x80;
        for (uint8_t fn = 0; fn < (multi ? 8 : 1); ++fn) scan_function(seg, bus, dev, fn);
    }
}

const Device* dev_at(uint32_t index) { return index < g_count ? &g_devices[index] : nullptr; }

}  // namespace

void add_ecam(uint64_t phys, uint16_t segment, uint8_t start_bus, uint8_t end_bus) {
    // Reject malformed ranges that would wrap or map outside x86 physical-address space.
    if (!phys || (phys & 0xFFFFF) || end_bus < start_bus) { g_ecam_inventory_valid=false; return; }
    uint64_t span = (uint64_t(end_bus) - start_bus + 1) << 20;
    if (phys >= (1ull << 52) || span > (1ull << 52) - phys) { g_ecam_inventory_valid=false; return; }
    for (uint32_t i=0;i<g_ecam_count;++i)
        if (g_ecam[i].segment==segment && start_bus<=g_ecam[i].end_bus && end_bus>=g_ecam[i].start_bus)
            g_ecam_inventory_valid=false;
    if (g_ecam_count < 4) g_ecam[g_ecam_count++] = {phys, segment, start_bus, end_bus};
    else g_ecam_inventory_valid=false;
}

void init() {
    g_count = 0;
    g_route_boot_valid = false;
    g_route_graph = {};
    mem::set(g_route_graph.parent, route_internal::kAbsent, sizeof(g_route_graph.parent));
    g_inventory_valid=g_ecam_inventory_valid && g_ecam_count>0;
    mem::set(g_scanned_buses, 0, sizeof(g_scanned_buses));
    // Segment 0 only: QEMU and ordinary PCs have one; host bridges with several functions are
    // separate root buses (bus number = function).
    uint32_t root_header = inventory_read32(0, 0, 0, 0, 0x0C);
    if ((inventory_read32(0, 0, 0, 0, 0) & 0xFFFF) == 0xFFFF) { g_inventory_valid=false; return; }
    if ((root_header >> 16) & 0x80) {
        for (uint8_t fn = 0; fn < 8; ++fn)
            if ((inventory_read32(0, 0, 0, fn, 0) & 0xFFFF) != 0xFFFF) scan_bus(0, fn, route_internal::kRoot);
    } else {
        scan_bus(0, 0, route_internal::kRoot);
    }
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    g_fixture_reachable_valid = device_mmio::fixture_profile_authorized() && g_inventory_valid;
#endif
    // A separate reachable-route fact, never a replacement for the full
    // inventory validity below. Uncovered ECAM buses are not claimed absent.
    g_route_boot_valid = g_inventory_valid && g_ecam_count == 1 &&
        !g_ecam[0].segment && !g_ecam[0].start_bus && !(root_header & (0x80u << 16));
    if (g_route_boot_valid) g_route_graph.last_bus = g_ecam[0].end_bus;
    // Only segment zero is enumerated. An advertised second segment or an
    // undiscovered aperture root means absence cannot be established.
    for (uint32_t i=0;i<g_ecam_count;++i) {
        const Ecam& e=g_ecam[i];
        if (e.segment) g_inventory_valid=false;
        for (unsigned bus=e.start_bus;bus<=e.end_bus;++bus)
            if (!g_scanned_buses[bus]) g_inventory_valid=false;
    }
}

bool matches_single_boot_ecam(uint64_t phys, uint16_t segment, uint8_t start_bus, uint8_t end_bus) {
    // Boot builds this immutable registry before driver loading. No access
    // to config space, BARs or ECAM pages is needed for this equality test.
    return g_ecam_inventory_valid && g_ecam_count == 1 &&
           g_ecam[0].phys == phys && g_ecam[0].segment == segment &&
           g_ecam[0].start_bus == start_bus && g_ecam[0].end_bus == end_bus;
}
bool uses_ecam() { return g_ecam_count > 0; }
uint32_t count() { return g_count; }
bool inventory_complete() { return g_inventory_valid; }

bool info(uint32_t index, Device& out) {
    const Device* d = dev_at(index);
    if (!d) return false;
    out = *d;
    return true;
}

const Device* get(uint32_t index) { return dev_at(index); }

int32_t find(uint16_t vendor_id, uint16_t device_id, uint32_t start) {
    for (uint32_t i = start; i < g_count; ++i) {
        const Device& d = g_devices[i];
        if ((vendor_id == 0xFFFF || d.vendor_id == vendor_id) && (device_id == 0xFFFF || d.device_id == device_id))
            return int32_t(i);
    }
    return -1;
}

int32_t find_class(uint8_t class_code, uint8_t subclass, uint32_t start) {
    for (uint32_t i = start; i < g_count; ++i) {
        const Device& d = g_devices[i];
        if ((class_code == 0xFF || d.class_code == class_code) && (subclass == 0xFF || d.subclass == subclass))
            return int32_t(i);
    }
    return -1;
}

uint32_t config_size(uint32_t index) {
    const Device* d = dev_at(index);
    if (!d || d->device >= 32 || d->function >= 8) return 0;
    return g_config_sizes[index];
}

namespace {
ConfigResult validate_config(uint32_t index, uint32_t offset, uint32_t width, const Device*& d) {
    d = dev_at(index);
    if (!d) return ConfigResult::InvalidDevice;
    if ((width != 1 && width != 2 && width != 4) || (offset & (width - 1))) return ConfigResult::InvalidArgument;
    if (!valid_range(offset, width, config_size(index))) return ConfigResult::Unsupported;
    uint32_t id;
    if (!raw_read(d->segment, d->bus, d->device, d->function, 0, 4, id)) return ConfigResult::IoError;
    if (id != (uint32_t(d->device_id) << 16 | d->vendor_id)) return ConfigResult::Gone;
    return ConfigResult::Ok;
}
}  // namespace

ConfigResult config_read(uint32_t index, uint32_t offset, uint32_t width, uint32_t& value) {
    value = 0xFFFFFFFF;
    const Device* d;
    ConfigResult result = validate_config(index, offset, width, d);
    if (result != ConfigResult::Ok) return result;
    return raw_read(d->segment, d->bus, d->device, d->function, offset, width, value)
        ? ConfigResult::Ok : ConfigResult::IoError;
}

namespace {
using RouteR = RouteResult;
using route_internal::PcieCapability;
struct LiveRoute {
    UpstreamRoute route;
    PcieCapability caps[kMaxDevices];
};

bool related(const UpstreamRoute& r, uint32_t index) {
    if (index == r.host) return true;
    for (uint32_t i = 0; i < r.bridge_count; ++i) if (index == r.bridges[i]) return true;
    return false;
}

RouteR boot_route(uint32_t endpoint, UpstreamRoute& out) {
    const auto* d = dev_at(endpoint);
    if (!d || d->header_type != 0 || route_internal::is_host(*d)) return RouteR::InvalidDevice;
    if (!g_route_boot_valid) return RouteR::Unavailable;
    return route_internal::resolve(g_devices, g_count, g_route_graph, endpoint, out)
        ? RouteR::Ok : RouteR::Conflict;
}

RouteR route_read(uint32_t index, uint32_t offset, uint32_t width, uint32_t& value) {
    switch (config_read(index, offset, width, value)) {
        case ConfigResult::Ok: return RouteR::Ok;
        case ConfigResult::Gone: return RouteR::Stale;
        case ConfigResult::Unsupported: return RouteR::Unsupported;
        case ConfigResult::InvalidArgument: return RouteR::InvalidArgument;
        case ConfigResult::InvalidDevice: return RouteR::InvalidDevice;
        default: return RouteR::IoError;
    }
}

// Check current identity of all enumerated participants and competing routes.
// Existing native writers take the same reservation lock as these callers.
// This is a consistent read-time fact, not a hotplug/replacement guarantee.
RouteR make_live_route(uint32_t endpoint, LiveRoute& out) {
    LiveRoute live{};
    RouteR r = boot_route(endpoint, live.route);
    if (r != RouteR::Ok) return r;
    const uint32_t top = live.route.bridge_count ? live.route.bridges[live.route.bridge_count - 1] : kNoRouteDevice;
    for (uint32_t i = 0; i < g_count; ++i) {
        const auto& d = g_devices[i];
        uint32_t id, cls, hdr;
        if ((r = route_read(i, 0, 4, id)) != RouteR::Ok ||
            (r = route_read(i, 8, 4, cls)) != RouteR::Ok ||
            (r = route_read(i, 0x0c, 4, hdr)) != RouteR::Ok) return r;
        if (!route_internal::identity_matches(d, g_route_graph.header[i], id, cls, hdr)) return RouteR::Stale;
        if (!route_internal::is_bridge(d)) continue;
        uint32_t buses;
        if ((r = route_read(i, 0x18, 4, buses)) != RouteR::Ok) return r;
        if (!route_internal::window_matches(g_route_graph.window[i], buses)) return RouteR::Stale;
        // Real capabilities, not the bridge class or its place in a range,
        // identify the PCIe root port. All reachable bridge lists are bounded.
        RouteR cap_result = RouteR::Ok;
        const auto read = [&](uint32_t off, uint32_t width, uint32_t& v) {
            cap_result = route_read(i, off, width, v);
            return cap_result == RouteR::Ok;
        };
        if (!route_internal::bridge_pcie_cap(read, live.caps[i]))
            return cap_result != RouteR::Ok ? cap_result : RouteR::Conflict;
        if (live.route.bridge_count && i == live.route.bridges[0])
            live.route.first_pcie_cap = live.caps[i].offset;
        if (live.caps[i].offset && live.caps[i].type == 4) {
            if (d.bus) return RouteR::Conflict;
            if (i == top) {
                live.route.root_port = uint8_t(i);
                live.route.root_pcie_cap = live.caps[i].offset;
            }
            else if (live.route.other_root_port == kNoRouteDevice) live.route.other_root_port = uint8_t(i);
        }
    }
    out = live;
    return RouteR::Ok;
}

bool same_route(const UpstreamRoute& a, const UpstreamRoute& b) {
    if (a.host != b.host || a.root_port != b.root_port || a.other_root_port != b.other_root_port ||
        a.bridge_count != b.bridge_count || a.root_pcie_cap != b.root_pcie_cap ||
        a.first_pcie_cap != b.first_pcie_cap) return false;
    for (uint32_t i = 0; i < a.bridge_count; ++i) if (a.bridges[i] != b.bridges[i]) return false;
    return true;
}

bool same_cap(const PcieCapability& a, const PcieCapability& b) {
    return a.offset == b.offset && a.type == b.type && a.version == b.version && a.end == b.end;
}
} // namespace

RouteResult resolve_upstream(uint32_t endpoint, UpstreamRoute& out) {
    sync::ScopedLock guard(g_reservation_lock);
    LiveRoute live{};
    auto r = make_live_route(endpoint, live);
    if (r == RouteR::Ok) out = live.route;
    return r;
}

RouteResult read_upstream(uint32_t endpoint, uint32_t ancestor, uint32_t offset, uint32_t width, uint32_t& out) {
    if ((width != 1 && width != 2 && width != 4) || (offset & (width - 1))) return RouteR::InvalidArgument;
    if (!dev_at(ancestor)) return RouteR::InvalidDevice;
    sync::ScopedLock guard(g_reservation_lock);
    UpstreamRoute boot{};
    auto r = boot_route(endpoint, boot);
    if (r != RouteR::Ok) return r;
    // Never read the caller-selected register on a sibling/foreign device.
    if (!related(boot, ancestor)) return RouteR::Unrelated;
    LiveRoute live{};
    if ((r = make_live_route(endpoint, live)) != RouteR::Ok) return r;
    if (!route_internal::readable(live.caps[ancestor], offset, width)) return RouteR::Unsupported;
    uint32_t value;
    if ((r = route_read(ancestor, offset, width, value)) != RouteR::Ok) return r;
    // Do not publish bytes after a failed identity/route/cap recheck. Native
    // config writes are locked out; physical replacement is still not owned.
    LiveRoute after{};
    if ((r = make_live_route(endpoint, after)) != RouteR::Ok) return r;
    if (!same_route(live.route, after.route) || !same_cap(live.caps[ancestor], after.caps[ancestor]))
        return RouteR::Stale;
    out = value;
    return RouteR::Ok;
}

bool upstream_route_selftest() {
    using namespace route_internal;
    // Real validator inputs in a private synthetic graph; no hardware is read
    // and no result is installed in the immutable boot evidence.
    Device devices[5]{};
    for (uint8_t i = 0; i < 5; ++i) { devices[i].vendor_id = 0x1234; devices[i].device_id = i + 1; }
    devices[0].class_code = 6;
    devices[1].device = 8; devices[1].header_type = 1; devices[1].class_code = 6; devices[1].subclass = 4;
    devices[2].bus = 1; devices[2].header_type = 1; devices[2].class_code = 6; devices[2].subclass = 4;
    devices[3].bus = 2; devices[3].device = 1;
    devices[4] = devices[1]; devices[4].device = 9;
    Graph g{};
    mem::set(g.parent, kAbsent, sizeof(g.parent)); g.parent[0] = kRoot;
    g.parent[1] = 1; g.parent[2] = 2; g.parent[3] = 4; g.last_bus = 3;
    g.window[1] = 0x020100; g.window[2] = 0x020201; g.window[4] = 0x030300;
    g.header[1] = g.header[2] = g.header[4] = 1;
    // Exact comparisons used by live verification: tolerate unrelated header
    // fields/secondary latency, never a changed ID, class, type or bus tuple.
    if (!identity_matches(devices[1], 1, 0x00021234, 0x06040000, 0x000100ff) ||
        identity_matches(devices[1], 1, 0x00031234, 0x06040000, 0x000100ff) ||
        identity_matches(devices[1], 1, 0x00021234, 0x06040100, 0x000100ff) ||
        identity_matches(devices[1], 1, 0x00021234, 0x06040000, 0x008100ff) ||
        !window_matches(g.window[1], 0xff020100) || window_matches(g.window[1], 0x030100)) return false;
    UpstreamRoute out{};
    if (!resolve(devices, 5, g, 3, out) || out.host != 0 || out.bridge_count != 2 ||
        out.bridges[0] != 2 || out.bridges[1] != 1 || related(out, 4) || related(out, 3) || !related(out, 0)) return false;
    auto bad = [&](const Graph& graph, uint32_t endpoint = 3) {
        UpstreamRoute sentinel{}; sentinel.host = 0x7b; sentinel.bridge_count = 0x7c;
        return !resolve(devices, 5, graph, endpoint, sentinel) && sentinel.host == 0x7b && sentinel.bridge_count == 0x7c;
    };
    Graph wrong = g; wrong.parent[2] = kAbsent; if (!bad(wrong)) return false;
    wrong = g; wrong.parent[2] = 1; if (!bad(wrong)) return false;
    wrong = g; wrong.window[1] = 0x030100; if (!bad(wrong)) return false; // overlapping siblings
    wrong = g; wrong.window[2] = 0x030201; if (!bad(wrong)) return false; // exceeds parent
    wrong = g; wrong.window[2] = 0x020101; if (!bad(wrong)) return false; // self/cycle
    wrong = g; wrong.last_bus = 1; if (!bad(wrong)) return false;
    wrong = g; wrong.parent[0] = kAbsent; if (!bad(wrong)) return false;
    wrong = g; wrong.header[0] = 0x80; if (!bad(wrong)) return false;
    if (!bad(g, 5) || !bad(g, 0) || !bad(g, 1)) return false;
    devices[4].device = devices[1].device; if (!bad(g)) return false; // duplicate BDF
    devices[4].device = 9;
    devices[4].segment = 1; if (!bad(g)) return false;
    devices[4].segment = 0;
    const Device saved = devices[4]; devices[4] = devices[0]; devices[4].device = 9;
    wrong = g; wrong.header[4] = 0; wrong.window[4] = 0; wrong.parent[3] = kAbsent;
    if (!bad(wrong)) return false; // duplicate host even with otherwise valid graph
    devices[4] = saved;
    devices[0].class_code = 0; if (!bad(g)) return false; devices[0].class_code = 6;
    // Flat path is a real host relationship, not a fabricated upstream port.
    devices[3].bus = 0; devices[3].device = 1;
    if (!resolve(devices, 5, g, 3, out) || out.host != 0 || out.bridge_count || related(out, 1)) return false;

    uint8_t bytes[256]{};
    auto read = [&](uint32_t off, uint32_t width, uint32_t& value) {
        if (width > sizeof(bytes) || off > sizeof(bytes) - width) return false;
        value = 0; for (uint32_t i = 0; i < width; ++i) value |= uint32_t(bytes[off + i]) << (8 * i);
        return true;
    };
    PcieCapability cap{};
    if (!bridge_pcie_cap(read, cap) || cap.offset) return false;
    bytes[6] = 0x10; bytes[0x34] = 0x40;
    bytes[0x40] = 0x10; bytes[0x41] = 0x80; bytes[0x42] = 0x42; // version2, type4
    bytes[0x80] = 1;
    if (!bridge_pcie_cap(read, cap) || cap.offset != 0x40 || cap.type != 4 || cap.end != 0x80 ||
        !readable(cap, 0, 4) || !readable(cap, 0x42, 2) || !readable(cap, 0x50, 4) ||
        readable(cap, 0x54, 4) || readable(cap, 0x43, 2) || readable(cap, 0xfffffffcu, 4)) return false;
    auto bad_cap = [&]() { PcieCapability c{}; c.offset = 0x7b; return !bridge_pcie_cap(read, c) && c.offset == 0x7b; };
    bytes[0x81] = 0x40; if (!bad_cap()) return false; bytes[0x81] = 0;
    bytes[0x80] = 0x10; if (!bad_cap()) return false; bytes[0x80] = 1;
    bytes[0x68] = 0x20; if (!bad_cap()) return false; bytes[0x68] = 0; // ARI unsupported
    bytes[0x41] = 0x60; if (!bad_cap()) return false; bytes[0x41] = 0x80; // truncated v2
    bytes[0x42] = 0x02; if (!bad_cap()) return false; bytes[0x42] = 0x42;
    bytes[0x34] = 0x41; if (!bad_cap()) return false; bytes[0x34] = 0;
    return bad_cap();
}

namespace {
using R = ReservationResult;
using P = ReservationPurpose;

bool overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    return a < b + m && b < a + n;
}

// Conservative resource snapshot: all assigned live apertures must agree with
// the boot inventory and not overlap other functions or ECAM. This is metadata
// validation only, not permission to map the physical pages.
R aperture_spans(uint32_t index, display::ApertureSpan (&spans)[6], uint32_t& count) {
    const auto* d = dev_at(index);
    count = 0;
    if (!d || d->header_type != 0) return R::InvalidDevice;
    for (uint32_t b = 0; b < 6; ++b) {
        uint64_t base = d->bar_address[b], bytes = d->bar_size[b];
        uint8_t flags = d->bar_flags[b];
        if (!bytes) {
            if (base || flags) return R::InvalidConfig;
            continue;
        }
        if (!base || bytes > ~uint64_t(0) - base || (bytes & (bytes - 1)) || (base & (bytes - 1)))
            return R::ResourceConflict;
        uint32_t raw;
        if (config_read(index, 0x10 + b * 4, 4, raw) != ConfigResult::Ok) return R::InvalidConfig;
        bool io = flags & kBarIo;
        uint64_t live = raw & (io ? ~3u : ~0xFu);
        if (bool(raw & 1) != io) return R::InvalidConfig;
        if (io) {
            if (flags != kBarIo || base >= 0x10000 || bytes > 0x10000 - base) return R::InvalidConfig;
        } else {
            if ((flags & ~(kBar64 | kBarPrefetchable)) || base >= (1ull << 52) ||
                bytes > (1ull << 52) - base || bool(raw & 8) != bool(flags & kBarPrefetchable))
                return R::InvalidConfig;
            if (flags & kBar64) {
                uint32_t high;
                if (((raw >> 1) & 3) != 2 || b >= 5 || d->bar_size[b + 1] || d->bar_address[b + 1] ||
                    d->bar_flags[b + 1] || config_read(index, 0x14 + b * 4, 4, high) != ConfigResult::Ok)
                    return R::InvalidConfig;
                live |= uint64_t(high) << 32;
            } else if (((raw >> 1) & 3) != 0 || base >= (1ull << 32) || bytes > (1ull << 32) - base)
                return R::InvalidConfig;
            for (uint32_t e = 0; e < g_ecam_count; ++e) {
                uint64_t span = (uint64_t(g_ecam[e].end_bus) - g_ecam[e].start_bus + 1) << 20;
                if (overlaps(base, bytes, g_ecam[e].phys, span)) return R::ResourceConflict;
            }
            spans[count++] = {base, bytes};
        }
        if (live != base) return R::InvalidConfig;
        for (uint32_t i = 0; i < g_count; ++i) {
            const auto& other = g_devices[i];
            for (uint32_t j = 0; j < 6; ++j) {
                if (i == index && j == b) continue;
                uint64_t a = other.bar_address[j], n = other.bar_size[j];
                if (!a || !n || bool(other.bar_flags[j] & kBarIo) != io) continue;
                if (n > ~uint64_t(0) - a || overlaps(base, bytes, a, n)) return R::ResourceConflict;
            }
        }
        if (flags & kBar64) ++b;
    }
    return count ? R::Reserved : R::ResourceConflict;
}

R display_available(uint32_t index) {
    // The registry only needs candidate physical memory spans for its factual
    // report. An active or ambiguous display takes precedence over optional
    // resource failures; a Headless result still requires the full live
    // aperture validation in quiescent_preattach under the reservation lock.
    const auto* d = dev_at(index);
    if (!d) return R::InvalidDevice;
    display::ApertureSpan spans[6]{};
    uint32_t count = 0;
    for (uint32_t b = 0; b < 6; ++b) {
        uint64_t base = d->bar_address[b], bytes = d->bar_size[b];
        if (!base || !bytes || (d->bar_flags[b] & kBarIo)) continue;
        if (bytes > ~uint64_t(0) - base) return R::UnknownDisplay;
        spans[count++] = {base, bytes};
    }
    if (!count) return R::UnknownDisplay;
    display::ActiveDisplayReport report{};
    display::active_display_report(spans, count, report);
    switch (report.relation) {
        case display::ActiveDisplayRelation::Headless: return R::Reserved;
        case display::ActiveDisplayRelation::Overlap: return R::ActiveDisplay;
        // Disjoint CPU-visible memory alone does NOT prove whether a GPU
        // powers a scanout. Do not reserve any potentially active display.
        case display::ActiveDisplayRelation::DisjointKnownMemory:
        case display::ActiveDisplayRelation::Unknown: return R::UnknownDisplay;
    }
    return R::UnknownDisplay;
}

R quiescent_preattach(uint32_t index) {
    const auto* d = dev_at(index);
    if (!d || d->header_type != 0) return R::InvalidDevice;
    auto read = [&](uint32_t off, uint32_t width, uint32_t& value) {
        return config_read(index, off, width, value) == ConfigResult::Ok;
    };
    uint32_t cmd, status, irq;
    if (!read(4, 2, cmd) || !read(6, 2, status) || !read(0x3C, 2, irq) ||
        uint8_t(irq >> 8) != d->irq_pin || d->irq_pin > 4)
        return R::InvalidConfig;
    if (cmd & 4) return R::ActiveDma; // no clearing firmware bus mastering
    // Legacy INTx source is absent or currently disabled; never mask it here.
    if ((status & 8) || (d->irq_pin && !(cmd & 0x400))) return R::ActiveInterrupt;
    if (status & 0x10) {
        uint32_t at;
        if (!read(0x34, 1, at)) return R::InvalidConfig;
        uint64_t seen = 0;
        while (at) {
            if (at < 0x40 || at > 0xFC || (at & 3) || (seen & (1ull << (at / 4)))) return R::InvalidConfig;
            seen |= 1ull << (at / 4);
            uint32_t hdr;
            if (!read(at, 4, hdr)) return R::InvalidConfig;
            uint32_t cap = hdr & 0xFF, ctrl = hdr >> 16;
            if ((cap == 0x05 && (ctrl & 1)) || (cap == 0x11 && (ctrl & 0x8000)))
                return R::ActiveInterrupt;
            if (cap == 0x01) {
                uint32_t pm;
                if (at > 0xF8 || !read(at + 4, 2, pm) || (pm & 3)) return R::InvalidConfig;
            }
            at = (hdr >> 8) & 0xFF;
        }
    }
    display::ApertureSpan spans[6]{};
    uint32_t count;
    return aperture_spans(index, spans, count);
}
} // namespace

ReservationResult reserve(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t& token) {
    token = 0;
    if (!owner || (purpose != P::LegacyProbe && purpose != P::Preattach) || !dev_at(index))
        return R::InvalidDevice;
    // Do not call display while holding the reservation lock (callbacks may
    // call PCI). Check competing reservations before optional provenance work.
    {
        sync::ScopedLock guard(g_reservation_lock);
        if (g_reservations[index].purpose != P::None) return R::Busy;
    }
    if (purpose == P::Preattach) {
        R r = display_available(index);
        if (r != R::Reserved) return r;
    }
    {
        sync::ScopedLock guard(g_reservation_lock);
        if (g_reservations[index].purpose != P::None) return R::Busy;
        uint32_t id;
        if (config_read(index, 0, 4, id) != ConfigResult::Ok) return R::InvalidDevice;
        if (purpose == P::Preattach) {
            R r = quiescent_preattach(index);
            if (r != R::Reserved) return r;
        }
        if (!g_next_token) return R::Exhausted;
        token = g_next_token++;
        g_reservations[index] = {owner, token, purpose};
    }
    if (purpose == P::Preattach) {
        // Recheck after publishing the software exclusion. A later display
        // change still cannot authorize hardware work: reservation_current
        // requires fresh provenance and no source activation. No writes here.
        R r = display_available(index);
        if (r != R::Reserved) {
            release_reservation(index, owner, purpose, token);
            token = 0;
            return r;
        }
    }
    return R::Reserved;
}

ReservationPurpose reservation_purpose(uint32_t index) {
    sync::ScopedLock guard(g_reservation_lock);
    return index < g_count ? g_reservations[index].purpose : P::None;
}

bool reservation_current(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t token) {
    if (!owner || !token || !dev_at(index)) return false;
    if (purpose == P::Preattach && display_available(index) != R::Reserved) return false;
    sync::ScopedLock guard(g_reservation_lock);
    const auto& r = g_reservations[index];
    if (r.owner != owner || r.token != token || r.purpose != purpose) return false;
    uint32_t id;
    return config_read(index, 0, 4, id) == ConfigResult::Ok &&
           (purpose != P::Preattach || quiescent_preattach(index) == R::Reserved);
}

bool release_reservation(uint32_t index, const void* owner, ReservationPurpose purpose, uint64_t token) {
    if (!owner || !token || !dev_at(index)) return false;
    sync::ScopedLock guard(g_reservation_lock);
    auto& r = g_reservations[index];
    if (r.owner != owner || r.token != token || r.purpose != purpose) return false;
    // Only software lifetime is released. The caller must already have removed
    // all its callbacks/mappings/sources; we do not claim to disable hardware.
    r = {};
    return true;
}

ConfigResult config_write(uint32_t index, uint32_t offset, uint32_t width, uint32_t value) {
    sync::ScopedLock guard(g_reservation_lock);
    const Device* d;
    ConfigResult result = validate_config(index, offset, width, d);
    if (result != ConfigResult::Ok) return result;
    if ((width == 1 && value > 0xFF) || (width == 2 && value > 0xFFFF)) return ConfigResult::InvalidArgument;
    if (protected_preattach(index)) return ConfigResult::Reserved;
    return raw_write(d->segment, d->bus, d->device, d->function, offset, width, value)
        ? ConfigResult::Ok : ConfigResult::IoError;
}

uint32_t read32(uint32_t index, uint16_t offset) {
    uint32_t value;
    config_read(index, offset, 4, value);
    return value;
}

uint16_t read16(uint32_t index, uint16_t offset) {
    uint32_t value;
    config_read(index, offset, 2, value);
    return uint16_t(value);
}

uint8_t read8(uint32_t index, uint16_t offset) {
    uint32_t value;
    config_read(index, offset, 1, value);
    return uint8_t(value);
}

void write32(uint32_t index, uint16_t offset, uint32_t value) {
    config_write(index, offset, 4, value);
}

void write16(uint32_t index, uint16_t offset, uint16_t value) {
    config_write(index, offset, 2, value);
}

void enable(uint32_t index, bool memory, bool io, bool bus_master) {
    sync::ScopedLock guard(g_reservation_lock);
    if (protected_preattach(index)) return;
    uint16_t command = read16(index, 0x04);
    if (io) command |= 1;
    if (memory) command |= 2;
    if (bus_master) command |= 4;
    write16(index, 0x04, command);
}

uint8_t find_capability(uint32_t index, uint8_t id, uint8_t after) {
    if (!(read16(index, 0x06) & 0x10)) return 0;  // status: no capability list
    uint8_t at = after ? read8(index, uint16_t(after + 1)) : read8(index, 0x34);
    for (int guard = 0; at >= 0x40 && guard < 48; ++guard) {
        at &= 0xFC;
        if (read8(index, at) == id) return at;
        at = read8(index, uint16_t(at + 1));
    }
    return 0;
}

namespace {
volatile uint32_t* msix_table(uint32_t index, uint8_t cap) {
    uint32_t table = read32(index, uint16_t(cap + 4));
    uint8_t* bar = static_cast<uint8_t*>(map_bar(index, table & 7));
    return bar ? reinterpret_cast<volatile uint32_t*>(bar + (table & ~7u)) : nullptr;
}
}  // namespace

uint32_t msix_enable(uint32_t index) {
    sync::ScopedLock guard(g_reservation_lock);
    if (protected_preattach(index)) return 0;
    uint8_t cap = find_capability(index, 0x11);
    if (!cap) return 0;
    uint16_t control = read16(index, uint16_t(cap + 2));
    uint32_t size = (control & 0x7FF) + 1;
    volatile uint32_t* table = msix_table(index, cap);
    if (!table) return 0;
    enable(index, true, false, false);
    for (uint32_t i = 0; i < size; ++i) table[i * 4 + 3] = 1;  // masked until routed
    write16(index, uint16_t(cap + 2), uint16_t((control | 0x8000) & ~0x4000));  // enable, unmask the function
    write16(index, 0x04, uint16_t(read16(index, 0x04) | 0x400));               // INTx off
    return size;
}

bool msix_route(uint32_t index, uint32_t entry, uint8_t vector) {
    sync::ScopedLock guard(g_reservation_lock);
    if (protected_preattach(index)) return false;
    uint8_t cap = find_capability(index, 0x11);
    if (!cap || entry > (read16(index, uint16_t(cap + 2)) & 0x7FFu)) return false;
    volatile uint32_t* e = msix_table(index, cap);
    if (!e) return false;
    e += entry * 4;
    uint64_t address = irq::msi_address();
    e[0] = uint32_t(address);
    e[1] = uint32_t(address >> 32);
    e[2] = irq::msi_data(vector);
    e[3] = 0;  // unmask
    return true;
}

bool msi_enable(uint32_t index, uint8_t vector) {
    sync::ScopedLock guard(g_reservation_lock);
    if (protected_preattach(index)) return false;
    uint8_t cap = find_capability(index, 0x05);
    if (!cap) return false;
    uint16_t control = read16(index, uint16_t(cap + 2));
    uint64_t address = irq::msi_address();
    write32(index, uint16_t(cap + 4), uint32_t(address));
    uint16_t data_at = uint16_t(cap + 8);
    if (control & 0x80) {  // 64-bit address
        write32(index, uint16_t(cap + 8), uint32_t(address >> 32));
        data_at = uint16_t(cap + 12);
    }
    write16(index, data_at, uint16_t(irq::msi_data(vector)));
    write16(index, uint16_t(cap + 2), uint16_t((control & ~0x70u) | 1));  // one vector, enabled
    write16(index, 0x04, uint16_t(read16(index, 0x04) | 0x400));         // INTx off
    return true;
}

void* map_bar(uint32_t index, uint32_t bar) {
    sync::ScopedLock guard(g_reservation_lock);
    if (protected_preattach(index)) return nullptr;
    const Device* d = dev_at(index);
    if (!d || bar >= 6 || (d->bar_flags[bar] & kBarIo) || d->bar_address[bar] == 0) return nullptr;
    return vmm::map_mmio(d->bar_address[bar], d->bar_size[bar]);
}

#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
bool fixture_verify_pci_inventory() {
    if (!device_mmio::fixture_profile_authorized() || !g_fixture_reachable_valid ||
        !g_ecam_count || !g_count) return false;
    // Recheck each actual enumerated function and any bridge's declared
    // secondary/subordinate bus extent. Never rescan with BAR probing.
    for (uint32_t i = 0; i < g_count; ++i) {
        const auto& d = g_devices[i];
        uint32_t cls, header;
        if (d.segment || config_read(i, 8, 4, cls) != ConfigResult::Ok ||
            config_read(i, 0xc, 4, header) != ConfigResult::Ok ||
            cls != ((uint32_t(d.class_code) << 24) | (uint32_t(d.subclass) << 16) |
                    (uint32_t(d.prog_if) << 8) | d.revision) ||
            ((header >> 16) & 0x7f) != d.header_type || d.header_type > 1) return false;
        if (d.header_type == 1) {
            uint32_t buses;
            if (config_read(i, 0x18, 4, buses) != ConfigResult::Ok) return false;
            uint8_t primary = uint8_t(buses), secondary = uint8_t(buses >> 8),
                    subordinate = uint8_t(buses >> 16);
            const Ecam* aperture = ecam_for(d.segment, secondary);
            if (primary != d.bus || !secondary || secondary == d.bus ||
                subordinate < secondary || !aperture || subordinate > aperture->end_bus ||
                !g_scanned_buses[secondary]) return false;
        }
        uint32_t bars = d.header_type == 0 ? 6 : 2;
        for (uint32_t bar = 0; bar < bars; ++bar) {
            uint32_t live;
            if (config_read(i, 0x10 + bar * 4, 4, live) != ConfigResult::Ok ||
                live != g_fixture_boot_bars[i][bar]) return false;
            // No unknown nonzero decoded address. The upper half of a
            // real 64-bit BAR is not a separate resource.
            if (bar && (d.bar_flags[bar - 1] & kBar64)) continue;
            if (!d.bar_size[bar] && (live & ((live & 1) ? ~3u : ~15u))) return false;
        }
        // Expansion ROM size is not tracked by the ordinary BAR inventory.
        // Refuse an enabled ROM rather than guessing its decode span.
        uint32_t rom;
        if (config_read(i, d.header_type == 0 ? 0x30 : 0x38, 4, rom) != ConfigResult::Ok ||
            (rom & 1)) return false;
    }
    // The ordinary global completeness bit is NOT changed. In this fixed
    // TCG test only, verify no unknown function zero lies on any advertised
    // uncovered bus. A live function or transport error fails closed; no
    // probing/writing anything on such a bus. The central fixture includes
    // no physical passthrough, hotplug or unconventional ARI topology.
    for (uint32_t i = 0; i < g_ecam_count; ++i) {
        const auto& e = g_ecam[i];
        if (e.segment) return false;
        for (unsigned bus = e.start_bus; bus <= e.end_bus; ++bus) {
            if (g_scanned_buses[bus]) continue;
            for (uint8_t dev = 0; dev < 32; ++dev) {
                uint32_t id;
                if (!raw_read(0, uint8_t(bus), dev, 0, 0, 4, id) || id != 0xffffffffu)
                    return false;
            }
        }
    }
    return true;
}

bool fixture_bar_fact(uint32_t index, FixtureBarFact& out) {
    if (!device_mmio::fixture_profile_authorized()) return false;
    // This is a factual lookup, not a mapping or reservation capability.
    sync::ScopedLock guard(g_reservation_lock);
    const auto* d = dev_at(index);
    // QEMU v11.1.3 pci-testdev sets PCI_CLASS_OTHERS (0x00ff) via
    // pci_config_set_class(), a little-endian 16-bit class/subclass field.
    // Keep this exact emulated identity: base class 0x00, subclass 0xff.
    if (!d || d->segment != 0 || d->header_type != 0 ||
        d->vendor_id != 0x1b36 || d->device_id != 0x0005 ||
        d->class_code != 0 || d->subclass != 0xff || d->prog_if != 0 || d->revision != 0 ||
        d->irq_pin || d->bar_flags[0] || d->bar_size[0] != pmm::kPageSize ||
        !d->bar_address[0] || (d->bar_address[0] & (pmm::kPageSize - 1))) return false;
    uint32_t cls, header, command;
    if (config_read(index, 8, 4, cls) != ConfigResult::Ok || cls != 0x00ff0000u ||
        config_read(index, 0xc, 4, header) != ConfigResult::Ok || ((header >> 16) & 0x7f) != 0 ||
        config_read(index, 4, 2, command) != ConfigResult::Ok) return false;
    display::ApertureSpan spans[6]{};
    uint32_t span_count = 0;
    // Re-use actual live BAR/ECAM/all-known-aperture overlap checks. Only
    // the one documented 4KiB MMIO BAR is used; other BARs are not mapped.
    if (aperture_spans(index, spans, span_count) != R::Reserved) return false;
    out = {index, command, d->bar_address[0], d->bar_size[0]};
    return true;
}
#endif

}  // namespace neko::pci
