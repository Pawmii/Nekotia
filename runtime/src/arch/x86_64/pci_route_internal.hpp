#pragma once
#include <neko/pci.hpp>

// Private, bounded validator shared by the actual boot-recursion evidence and
// its synthetic negative tests. It never reads or writes hardware itself.
namespace neko::pci::route_internal {

constexpr uint8_t kAbsent = kNoRouteDevice;
constexpr uint8_t kRoot = 0xfe;
static_assert(kMaxDevices < kRoot);

struct Graph {
    uint8_t parent[256]; // actual recursion edge (device index), root, or absent
    uint32_t window[kMaxDevices]; // exact low 24 bits of boot Type-1 bus register
    uint8_t header[kMaxDevices]; // type plus multifunction fact at actual inventory read
    uint8_t last_bus;
};

inline bool is_bridge(const Device& d) {
    return d.header_type == 1 && d.class_code == 6 && d.subclass == 4;
}
inline bool is_host(const Device& d) {
    return d.header_type == 0 && d.class_code == 6 && d.subclass == 0;
}
inline uint8_t primary(uint32_t w) { return uint8_t(w); }
inline uint8_t secondary(uint32_t w) { return uint8_t(w >> 8); }
inline uint8_t subordinate(uint32_t w) { return uint8_t(w >> 16); }

// Refuse unsupported layouts instead of selecting a host by proximity or an
// ancestor merely because its range covers the endpoint. Validate ALL actual
// reachable bridge edges, including competing/sibling declarations.
inline bool resolve(const Device* devices, uint32_t count, const Graph& g,
                    uint32_t endpoint, UpstreamRoute& out) {
    if (!devices || !count || count > kMaxDevices || endpoint >= count ||
        g.parent[0] != kRoot || devices[endpoint].header_type != 0 || is_host(devices[endpoint]))
        return false;
    uint8_t host = kAbsent;
    for (uint32_t i = 0; i < count; ++i) {
        const Device& d = devices[i];
        if (d.segment || d.device >= 32 || d.function >= 8 || d.bus > g.last_bus ||
            d.vendor_id == 0xffff || !d.vendor_id || d.header_type > 1 ||
            (g.header[i] & 0x7f) != d.header_type ||
            g.parent[d.bus] == kAbsent || (d.bus && g.parent[d.bus] >= count)) return false;
        for (uint32_t j = 0; j < i; ++j) {
            const Device& o = devices[j];
            if (d.bus == o.bus && d.device == o.device && d.function == o.function) return false;
        }
        if (is_host(d)) {
            // Exactly the single bus-zero host accepted by the boot root scan.
            if (host != kAbsent || d.bus || d.device || d.function) return false;
            host = uint8_t(i);
        }
        if (d.header_type == 0) {
            if (g.window[i] || (d.class_code == 6 && d.subclass == 4)) return false;
            continue;
        }
        uint32_t w = g.window[i];
        if (!is_bridge(d) || (w >> 24) || primary(w) != d.bus || secondary(w) <= d.bus ||
            subordinate(w) < secondary(w) || subordinate(w) > g.last_bus ||
            g.parent[secondary(w)] != i) return false;
        if (d.bus) {
            const uint32_t p = g.window[g.parent[d.bus]];
            if (secondary(p) != d.bus || secondary(w) <= secondary(p) || subordinate(w) > subordinate(p))
                return false;
        }
        // Siblings on a primary bus must have disjoint downstream windows.
        // Together with strict nesting this excludes ambiguous ranges globally.
        for (uint32_t j = 0; j < i; ++j) {
            if (devices[j].header_type != 1 || devices[j].bus != d.bus) continue;
            uint32_t q = g.window[j];
            if (secondary(w) <= subordinate(q) && secondary(q) <= subordinate(w)) return false;
        }
    }
    if (host == kAbsent || (g.header[host] & 0x80)) return false;
    for (uint32_t bus = 1; bus < 256; ++bus) {
        const uint8_t edge = g.parent[bus];
        if (edge == kAbsent) continue;
        if (bus > g.last_bus || edge >= count || !is_bridge(devices[edge]) ||
            secondary(g.window[edge]) != bus || devices[edge].bus >= bus) return false;
    }
    UpstreamRoute route{};
    route.host = host;
    route.root_port = route.other_root_port = kAbsent;
    uint8_t bus = devices[endpoint].bus;
    while (bus) {
        uint8_t edge = g.parent[bus];
        if (edge >= count || route.bridge_count >= kMaxDevices) return false;
        route.bridges[route.bridge_count++] = edge;
        bus = devices[edge].bus; // strictly decreases, already validated
    }
    out = route;
    return true;
}

inline bool identity_matches(const Device& d, uint8_t boot_header, uint32_t id, uint32_t cls, uint32_t hdr) {
    return id == (uint32_t(d.device_id) << 16 | d.vendor_id) &&
           cls == (uint32_t(d.class_code) << 24 | uint32_t(d.subclass) << 16 |
                   uint32_t(d.prog_if) << 8 | d.revision) && uint8_t(hdr >> 16) == boot_header;
}
inline bool window_matches(uint32_t boot, uint32_t live) { return boot == (live & 0xffffffu); }

struct PcieCapability {
    uint8_t offset, type, version;
    uint16_t end; // next higher capability or conventional-space end
};

// Follow the complete standard capability list; malformed/cyclic/duplicate
// PCIe capability data never supplies a port type or a read range.
template<class Read>
inline bool bridge_pcie_cap(Read read, PcieCapability& out) {
    PcieCapability found{};
    uint32_t status = 0, at = 0;
    if (!read(6, 2, status)) return false;
    if (!(status & 0x10)) { out = found; return true; }
    if (!read(0x34, 1, at) || !at) return false;
    uint64_t seen = 0;
    while (at) {
        if (at < 0x40 || at > 0xfc || (at & 3)) return false;
        uint64_t bit = uint64_t(1) << (at / 4);
        if (seen & bit) return false;
        seen |= bit;
        uint32_t hdr = 0;
        if (!read(at, 2, hdr)) return false;
        if ((hdr & 0xff) == 0x10) {
            if (found.offset) return false;
            uint32_t flags = 0;
            if (!read(at + 2, 2, flags)) return false;
            found.offset = uint8_t(at);
            found.version = uint8_t(flags & 15);
            found.type = uint8_t((flags >> 4) & 15);
            if ((found.version != 1 && found.version != 2) || found.type < 4 || found.type > 8)
                return false; // actual Type-1 bridge PCIe port types only
        }
        at = hdr >> 8;
    }
    if (found.offset) {
        found.end = 0x100;
        for (uint32_t n = uint32_t(found.offset) + 4; n < 0x100; n += 4) {
            if (seen & (uint64_t(1) << (n / 4))) { found.end = uint16_t(n); break; }
        }
        if (uint32_t(found.offset) + 4 > found.end) return false;
        // Boot recursion supports conventional device/function enumeration,
        // not ARI forwarding. A PCIe v2 downstream/root port's actual Device
        // Control 2 must be present and must not enable alternate routing.
        if (found.version == 2 && (found.type == 4 || found.type == 6 || found.type == 8)) {
            uint32_t control2 = 0;
            if (uint32_t(found.offset) + 0x2a > found.end ||
                !read(uint32_t(found.offset) + 0x28, 2, control2) || (control2 & 0x20)) return false;
        }
    }
    out = found;
    return true;
}

inline bool readable(const PcieCapability& cap, uint32_t off, uint32_t width) {
    if ((width != 1 && width != 2 && width != 4) || (off & (width - 1))) return false;
    if (off < 0x40 && width <= 0x40 - off) return true;
    // Native read-only foundation: common PCIe header and basic device/link
    // registers up to Link Status. No vendor-specific or extended range grant.
    if (!cap.offset || off < cap.offset || off >= cap.end || width > cap.end - off) return false;
    return off < uint32_t(cap.offset) + 0x14 && width <= uint32_t(cap.offset) + 0x14 - off;
}

} // namespace neko::pci::route_internal
