// ACPI table discovery: RSDP -> XSDT/RSDT -> MADT, MCFG and read-only DMA
// remapping firmware inventory. DMAR/IVRS layouts follow Intel VT-d Architecture
// Specification §8 and AMD IOMMU Specification #48882 §5.2 / ACPICA definitions.
// No remapping unit registers are mapped, read, or programmed here.
#include "arch.hpp"
#include "deadline_timer_internal.hpp"
#include <neko/acpi_namespace.hpp>
#include <neko/pci.hpp>
#include <neko/dma_topology.hpp>
#include <neko/acpi_mcfg.hpp>
#include <neko/system_facts.hpp>

namespace neko::acpi_namespace {
Report report() {
    // The native ACPI implementation below discovers static SDTs; it has
    // no AML namespace manager or operation/event handlers. This is an OS
    // service capability, not an inference from table contents or their
    // absence. A future real namespace engine must replace this profile and
    // independently establish rechargeable-slot knowledge.
    return {Service::Unavailable, RechargeableSlot::Unknown};
}
}

namespace neko::arch {
namespace {
using namespace dma_topology;

struct __attribute__((packed)) Rsdp {
    char signature[8];
    uint8_t checksum;
    char oem[6];
    uint8_t revision;
    uint32_t rsdt;
    uint32_t length;
    uint64_t xsdt;
    uint8_t extended_checksum;
    uint8_t reserved[3];
};
struct __attribute__((packed)) SdtHeader {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem[6];
    char oem_table[8];
    uint32_t oem_revision;
    uint32_t creator;
    uint32_t creator_revision;
};
struct __attribute__((packed)) Madt {
    SdtHeader header;
    uint32_t lapic_address;
    uint32_t flags;
};

constexpr uint32_t kMaxTable = 1u << 20;
constexpr uint32_t kMaxRootEntries = 256, kMaxChildBytes = 8u << 20;
constexpr uint32_t kMaxStructures = 512;
constexpr uint16_t kMaxUnits = 32, kMaxPaths = 192, kMaxRanges = 256, kReserved = 0xFFFF;
constexpr uint8_t kMaxHops = 16;
constexpr uint64_t kPhysLimit = 1ull << 52;
constexpr uint64_t kPage = 4096;

// Firmware facts only. Register base is an internal identity key for detecting
// repeated IVHD versions / conflicting descriptions; it is never dereferenced
// or exposed as a usable device aperture.
struct Unit {
    uint64_t identity;
    uint16_t segment, iommu_id;
    uint8_t type;
    bool all, incomplete;
};
struct Path {
    uint16_t segment, unit;
    uint8_t type, bus, hops;
    uint8_t devfn[kMaxHops];
};
struct Range {
    uint16_t unit, first, last;
    bool uncertain, all;
};
struct Topology {
    Unit units[kMaxUnits];
    Path paths[kMaxPaths];
    Range ranges[kMaxRanges];
    uint16_t unit_count, path_count, range_count;
    uint8_t width;
    bool incomplete, ivmd;
};
Topology topo{};
bool root_complete = false, dmar_seen = false, ivrs_seen = false, topology_invalid = false;
system_facts::Fact s0_idle = system_facts::Fact::Unknown;

// Boot publishes at most one bounded, actual checksum-verified snapshot.
// This is independent of AML availability and of DMA remapping policy.
acpi_mcfg::Table mcfg_snapshot{};
acpi_mcfg::State mcfg_state = acpi_mcfg::State::Unknown;
bool mcfg_sealed = false;


uint16_t u16(const uint8_t* p) { uint16_t v; mem::copy(&v, p, 2); return v; }
uint32_t u32(const uint8_t* p) { uint32_t v; mem::copy(&v, p, 4); return v; }
uint64_t u64(const uint8_t* p) { uint64_t v; mem::copy(&v, p, 8); return v; }

bool checksum_ok(const void* p, size_t n) {
    uint8_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum = uint8_t(sum + static_cast<const uint8_t*>(p)[i]);
    return sum == 0;
}
bool sig(const char* a, const char* b) { return mem::compare(a, b, 4) == 0; }

// Bound every firmware-pointer mapping before map_mmio. This path may need
// reserved EBDA/ACPI pages (especially legacy BIOS), but the pointer must come
// from the bootloader or verified RSDP/root. Never map a DRHD/IVHD register base.
const void* map_span(uint64_t phys, uint32_t bytes, uint64_t hhdm) {
    if (!phys || !bytes || bytes > kMaxTable || phys >= kPhysLimit ||
        bytes > kPhysLimit - phys || !hhdm || hhdm >= vmm::kHeapBase ||
        phys >= vmm::kHeapBase - hhdm || bytes > vmm::kHeapBase - hhdm - phys)
        return nullptr;
    auto* p = vmm::map_mmio(phys, bytes);
    if (reinterpret_cast<uint64_t>(p) != hhdm + phys) return nullptr;
    uint64_t start = phys & ~(kPage - 1), end = (phys + bytes + kPage - 1) & ~(kPage - 1);
    for (uint64_t page = start; page < end; page += kPage)
        if (vmm::translate(hhdm + page) != page) return nullptr;
    return p;
}
const SdtHeader* map_header(uint64_t phys, uint64_t hhdm) {
    return static_cast<const SdtHeader*>(map_span(phys, sizeof(SdtHeader), hhdm));
}
const SdtHeader* map_sdt(uint64_t phys, uint64_t hhdm, const SdtHeader* header) {
    if (!header) return nullptr;
    uint32_t bytes = header->length;
    if (bytes < sizeof(SdtHeader) || bytes > kMaxTable) return nullptr;
    auto* h = static_cast<const SdtHeader*>(map_span(phys, bytes, hhdm));
    return h && h->length == bytes && checksum_ok(h, bytes) ? h : nullptr;
}

bool parse_madt(const Madt* madt, MadtInfo& out) {
    if (madt->header.length < sizeof(Madt)) return false;
    out.lapic_phys = madt->lapic_address;
    auto* p = reinterpret_cast<const uint8_t*>(madt) + sizeof(Madt);
    size_t left = madt->header.length - sizeof(Madt);
    while (left) {
        if (left < 2 || p[1] < 2 || p[1] > left) return false;
        switch (p[0]) {
            case 0: // processor local APIC
                if (p[1] < 8) return false;
                if (u32(p + 4) & 3) ++out.cpu_count;
                break;
            case 1: // IOAPIC
                if (p[1] < 12) return false;
                if (out.ioapic_count < 4) {
                    auto& io = out.ioapics[out.ioapic_count++];
                    io.id = p[2]; io.phys = u32(p + 4); io.gsi_base = u32(p + 8);
                }
                break;
            case 2: // interrupt source override
                if (p[1] < 10) return false;
                if (out.override_count < 16) {
                    auto& o = out.overrides[out.override_count++];
                    o.source = p[3]; o.gsi = u32(p + 4); o.flags = u16(p + 8);
                }
                break;
            case 5: // LAPIC address override
                if (p[1] < 12) return false;
                out.lapic_phys = u64(p + 4);
                break;
        }
        left -= p[1];
        p += p[1];
    }
    return true;
}
acpi_mcfg::State classify_mcfg(const uint8_t* p, uint32_t n) {
    using State = acpi_mcfg::State;
    constexpr uint32_t header = sizeof(SdtHeader) + 8;
    if (!p || n < header || n > kMaxTable || !sig(reinterpret_cast<const char*>(p), "MCFG") ||
        u32(p + 4) != n || !checksum_ok(p, n) || (n - header) % 16 || n == header)
        return State::Invalid;
    for (uint32_t i = sizeof(SdtHeader); i < header; ++i)
        if (p[i]) return State::Invalid;
    // Do not infer vendor support from broader native PCI syntax. The
    // pinned consumer expands start>=end to bus255 and collapses entries
    // for an existing segment. Only the proven single segment0/start0
    // compatible window is offered through the copied-table interface.
    if (n != acpi_mcfg::kBytes || p[8] != 1) return State::UnsupportedLayout;
    const uint8_t* a = p + header;
    const uint64_t base = u64(a);
    const uint16_t segment = u16(a + 8);
    const uint8_t start = a[10], end = a[11];
    if (!base || (base & ((1ull << 20) - 1)) || end < start || u32(a + 12))
        return State::Invalid;
    const uint64_t span = (uint64_t(end) - start + 1) << 20;
    if (base >= kPhysLimit || span > kPhysLimit - base) return State::Invalid;
    return segment == 0 && start == 0 && end > 0 ? State::Ready : State::UnsupportedLayout;
}

bool mcfg_matches_boot() {
    const uint8_t* p = mcfg_snapshot.bytes;
    if (classify_mcfg(p, sizeof(mcfg_snapshot.bytes)) != acpi_mcfg::State::Ready) return false;
    constexpr uint32_t header = sizeof(SdtHeader) + 8;
    const uint8_t* a = p + header;
    return pci::matches_single_boot_ecam(u64(a), u16(a + 8), a[10], a[11]);
}

void seal_mcfg(bool seen, bool duplicate) {
    using State = acpi_mcfg::State;
    // Completeness is necessary to rule out an unseen/conflicting MCFG.
    // Known malformed/duplicate evidence remains Invalid; otherwise a
    // partial root never publishes a copy or an apparent absence.
    if (duplicate || mcfg_state == State::Invalid) mcfg_state = State::Invalid;
    else if (!root_complete) mcfg_state = State::Unknown;
    else if (!seen) mcfg_state = State::Absent;
    else if (mcfg_state == State::Ready && !mcfg_matches_boot()) mcfg_state = State::Invalid;
    if (mcfg_state != State::Ready) mem::set(mcfg_snapshot.bytes, 0, sizeof(mcfg_snapshot.bytes));
    mcfg_sealed = true;
}

// Pure source-format fixtures only. No input fixture is ever installed as
// an ECAM window or returned from the actual firmware snapshot.
bool mcfg_classifier_check() {
    using State = acpi_mcfg::State;
    uint8_t p[76]{};
    constexpr uint32_t header = sizeof(SdtHeader) + 8;
    auto put32 = [&](uint32_t offset, uint32_t v) { mem::copy(p + offset, &v, sizeof(v)); };
    auto put64 = [&](uint32_t offset, uint64_t v) { mem::copy(p + offset, &v, sizeof(v)); };
    auto fixsum = [&](uint32_t bytes) {
        put32(4, bytes);
        p[9] = 0;
        uint8_t sum = 0;
        for (uint32_t i = 0; i < bytes; ++i) sum = uint8_t(sum + p[i]);
        p[9] = uint8_t(0 - sum);
    };
    auto make = [&]() {
        mem::set(p, 0, sizeof(p));
        mem::copy(p, "MCFG", 4);
        p[8] = 1;
        put64(header, 0xe0000000ull);
        p[header + 11] = 255;
        fixsum(acpi_mcfg::kBytes);
    };
    auto expect = [&](State expected) { return classify_mcfg(p, acpi_mcfg::kBytes) == expected; };
    make();
    if (!expect(State::Ready)) return false;
    p[10] ^= 1;
    if (!expect(State::Invalid)) return false;
    make(); p[0] = 'X'; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); p[36] = 1; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); p[header + 12] = 1; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); put64(header, 0xe0000001ull); fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); put64(header, kPhysLimit - (1ull << 20)); fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); p[header + 10] = 1; p[header + 11] = 0; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::Invalid)) return false;
    make(); p[header + 11] = 0; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::UnsupportedLayout)) return false;
    make(); p[header + 8] = 1; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::UnsupportedLayout)) return false;
    make(); p[header + 10] = 1; fixsum(acpi_mcfg::kBytes);
    if (!expect(State::UnsupportedLayout)) return false;
    make(); fixsum(61);
    if (classify_mcfg(p, 61) != State::Invalid) return false;
    make(); mem::copy(p + acpi_mcfg::kBytes, p + header, 16); fixsum(sizeof(p));
    return classify_mcfg(p, sizeof(p)) == State::UnsupportedLayout;
}

bool parse_mcfg(const SdtHeader* h) {
    if (h->length < sizeof(SdtHeader) + 8 || (h->length - sizeof(SdtHeader) - 8) % 16) return false;
    auto* p = reinterpret_cast<const uint8_t*>(h) + sizeof(SdtHeader) + 8;
    size_t left = h->length - sizeof(SdtHeader) - 8;
    for (; left; p += 16, left -= 16) pci::add_ecam(u64(p), u16(p + 8), p[10], p[11]);
    return true;
}

bool valid_sdt(const uint8_t* p, uint32_t n, const char* signature) {
    return n >= 48 && n <= kMaxTable && sig(reinterpret_cast<const char*>(p), signature) &&
           u32(p + 4) == n && checksum_ok(p, n);
}

bool add_dmar_paths(Topology& t, const uint8_t* p, uint32_t n, uint16_t segment, uint16_t unit) {
    uint32_t entries = 0;
    while (n) {
        if (++entries > kMaxStructures || n < 6 || p[1] < 6 || p[1] > n || (p[1] - 6) % 2)
            return false;
        uint8_t type = p[0], bytes = p[1], hops = uint8_t((bytes - 6) / 2);
        if ((type == 1 || type == 2) && (!hops || hops > kMaxHops)) return false;
        for (uint8_t i = 0; i < hops; ++i)
            if (p[6 + i * 2] >= 32 || p[7 + i * 2] >= 8) return false;
        if (type == 1 || type == 2) {
            if (t.path_count == kMaxPaths) return false;
            auto& path = t.paths[t.path_count++];
            path.segment = segment; path.unit = unit; path.type = type; path.bus = p[5]; path.hops = hops;
            for (uint8_t i = 0; i < hops; ++i)
                path.devfn[i] = uint8_t(p[6 + i * 2] * 8 + p[7 + i * 2]);
        } else if (type != 3 && type != 4) {
            // IOAPIC and HPET are not ordinary PCI requesters. ACPI namespace
            // or other unresolved scope types make PCI coverage uncertain.
            if (unit == kReserved) t.incomplete = true;
            else t.units[unit].incomplete = true;
        }
        p += bytes; n -= bytes;
    }
    return true;
}

bool parse_dmar(Topology& t, const uint8_t* p, uint32_t n) {
    if (!valid_sdt(p, n, "DMAR") || p[36] < 31 || p[36] >= 64) return false;
    t.width = uint8_t(p[36] + 1);
    p += 48; n -= 48;
    uint32_t entries = 0;
    while (n) {
        if (++entries > kMaxStructures || n < 4) return false;
        uint16_t type = u16(p), bytes = u16(p + 2);
        if (bytes < 4 || bytes > n) return false;
        if (type == 0) {
            if (bytes < 16 || t.unit_count == kMaxUnits) return false;
            uint64_t identity = u64(p + 8);
            uint64_t span = 1ull << (12 + (p[5] & 0xF));
            if (!identity || identity >= kPhysLimit || span > kPhysLimit - identity || (identity & (span - 1))) return false;
            uint16_t unit = t.unit_count++;
            t.units[unit] = {identity, u16(p + 6), 0, 0, bool(p[4] & 1), bool((p[4] & ~1u) || (p[5] & 0xF0))};
            for (uint16_t v = 0; v < unit; ++v) {
                // Duplicate unit identities or INCLUDE_PCI_ALL preceding an
                // explicit unit for the segment make the coverage ambiguous.
                if (t.units[v].identity == identity ||
                    (t.units[v].segment == t.units[unit].segment && t.units[v].all))
                    t.units[unit].incomplete = t.units[v].incomplete = true;
            }
            if (!add_dmar_paths(t, p + 16, bytes - 16, t.units[unit].segment, unit)) return false;
        } else if (type == 1) {
            if (bytes < 24) return false;
            uint64_t base = u64(p + 8), end = u64(p + 16);
            if (base > end || end >= kPhysLimit || (base & (kPage - 1)) || (end & (kPage - 1)) != kPage - 1)
                return false;
            uint16_t before = t.path_count;
            if (!add_dmar_paths(t, p + 24, bytes - 24, u16(p + 6), kReserved)) return false;
            if (t.path_count == before || u16(p + 4)) t.incomplete = true;
        } else if (type > 6) {
            // Unknown future record: don't assert complete coverage.
            t.incomplete = true;
        } else {
            // Known supplemental ATS/affinity/namespace records aren't DRHD
            // ownership descriptions. Bound minimum size before skipping.
            const uint8_t minimum[] = {16,24,8,20,8,8,8};
            if (bytes < minimum[type]) return false;
        }
        p += bytes; n -= bytes;
    }
    return t.unit_count != 0;
}

bool add_range(Topology& t, uint16_t unit, uint16_t first, uint16_t last, bool uncertain, bool all = false) {
    if (first > last || t.range_count == kMaxRanges) return false;
    t.ranges[t.range_count++] = {unit, first, last, uncertain, all};
    return true;
}
bool parse_ivhd_entries(Topology& t, const uint8_t* p, uint32_t n, uint16_t unit) {
    bool range = false, uncertain = false;
    uint16_t first = 0;
    uint32_t entries = 0;
    while (n) {
        if (++entries > kMaxStructures || n < 4) return false;
        uint8_t type = p[0];
        uint32_t bytes;
        if (type < 0x80) bytes = 4u << (type >> 6);
        else if (type == 0xF0) {
            if (n < 22) return false;
            bytes = 22u + p[21]; // variable ACPI namespace entry, not PCI scope
        } else return false;
        if (bytes > n) return false;
        uint16_t id = u16(p + 1);
        switch (type) {
            case 0x00: case 0x40: break; // padding
            case 0x01:
                if (range || !add_range(t, unit, 0, 0xFFFF, false, true)) return false;
                break;
            case 0x02: case 0x42: case 0x46:
                if (range || !add_range(t, unit, id, id, type != 0x02)) return false;
                if (type == 0x42) t.units[unit].incomplete = true; // alias may affect other requester
                break;
            case 0x03: case 0x43: case 0x47:
                if (range) return false;
                range = true; first = id; uncertain = type != 0x03;
                if (type == 0x43) t.units[unit].incomplete = true;
                break;
            case 0x04:
                if (!range || !add_range(t, unit, first, id, uncertain)) return false;
                range = false;
                break;
            case 0x48:
                // Known non-enumerable IOAPIC/HPET special IDs. If their
                // requester is also enumerated, keep that scope uncertain.
                if (p[7] == 1 || p[7] == 2) {
                    uint16_t special = u16(p + 5);
                    if (!add_range(t, unit, special, special, true)) return false;
                } else t.units[unit].incomplete = true;
                break;
            case 0xF0: // ACPI namespace identity unresolved
                t.units[unit].incomplete = true;
                break;
            default:
                t.units[unit].incomplete = true;
                break;
        }
        p += bytes; n -= bytes;
    }
    return !range;
}

bool parse_ivrs(Topology& t, const uint8_t* p, uint32_t n) {
    if (!valid_sdt(p, n, "IVRS")) return false;
    uint32_t phys_width = (u32(p + 36) >> 8) & 0x7F;
    t.width = phys_width >= 32 && phys_width <= 64 ? uint8_t(phys_width) : 0;
    if (!t.width) t.incomplete = true;
    p += 48; n -= 48;
    uint32_t entries = 0;
    while (n) {
        if (++entries > kMaxStructures || n < 6) return false;
        uint8_t type = p[0];
        uint16_t bytes = u16(p + 2);
        if (bytes < 6 || bytes > n) return false;
        if (type == 0x10 || type == 0x11 || type == 0x40) {
            uint32_t header = type == 0x10 ? 24 : 40;
            if (bytes < header || t.unit_count == kMaxUnits) return false;
            uint64_t identity = u64(p + 8);
            if (!identity || identity >= kPhysLimit || (identity & (kPage - 1))) return false;
            uint16_t unit = t.unit_count++;
            t.units[unit] = {identity, u16(p + 16), u16(p + 4), type, false, false};
            if (!parse_ivhd_entries(t, p + header, bytes - header, unit)) return false;
        } else if (type >= 0x20 && type <= 0x22) {
            if (bytes < 32) return false;
            // Memory definitions may impose reserved/exclusion constraints.
            // Never turn an IVMD into a permitted/identity mapping. Report
            // that these constraints still require scoped interpretation.
            t.ivmd = true;
        } else t.incomplete = true;
        p += bytes; n -= bytes;
    }
    return t.unit_count != 0;
}

FirmwareInfo firmware_info() {
    FirmwareInfo f{};
    f.source = dmar_seen && ivrs_seen ? Source::Conflicting : dmar_seen ? Source::IntelDmar : ivrs_seen ? Source::AmdIvrs : Source::None;
    f.incomplete = !root_complete || topo.incomplete;
    if (dmar_seen && ivrs_seen) f.state = FirmwareState::Conflict;
    else if (topology_invalid) f.state = FirmwareState::Invalid;
    else if (!root_complete) f.state = FirmwareState::Unknown;
    else if (!dmar_seen && !ivrs_seen) f.state = FirmwareState::Absent;
    else f.state = FirmwareState::Valid;
    if (f.state == FirmwareState::Valid) {
        f.host_address_bits = topo.width;
        f.unit_count = topo.unit_count;
    }
    return f;
}

uint16_t rid(const pci::Device& d) { return uint16_t(uint16_t(d.bus) << 8 | d.device << 3 | d.function); }

int32_t find_function(uint16_t segment, uint16_t requester) {
    int32_t found = -1;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d->segment != segment || rid(*d) != requester) continue;
        uint32_t id;
        if (found >= 0 || pci::config_read(i, 0, 4, id) != pci::ConfigResult::Ok) return -1;
        found = int32_t(i);
    }
    return found;
}
bool bridge_buses(uint32_t index, uint8_t& secondary, uint8_t& subordinate) {
    const auto* d = pci::get(index);
    uint32_t buses;
    if (!d || d->header_type != 1 || pci::config_read(index, 0x18, 4, buses) != pci::ConfigResult::Ok ||
        uint8_t(buses) != d->bus) return false;
    secondary = uint8_t(buses >> 8); subordinate = uint8_t(buses >> 16);
    return secondary && secondary != d->bus && subordinate >= secondary;
}
enum class PathMatch { No, Yes, Unknown };
PathMatch path_matches(const Path& path, const pci::Device& target) {
    if (path.segment != target.segment) return PathMatch::No;
    uint8_t bus = path.bus, upper = 0xFF;
    for (uint8_t i = 0; i + 1 < path.hops; ++i) {
        int32_t index = find_function(path.segment, uint16_t(uint16_t(bus) << 8 | path.devfn[i]));
        uint8_t next, high;
        if (index < 0 || !bridge_buses(uint32_t(index), next, high) || high > upper)
            return PathMatch::Unknown;
        bus = next; upper = high;
    }
    uint16_t final = uint16_t(uint16_t(bus) << 8 | path.devfn[path.hops - 1]);
    if (path.type == 1) return final == rid(target) ? PathMatch::Yes : PathMatch::No;
    int32_t final_index = find_function(path.segment, final);
    uint8_t low, high;
    if (final_index < 0 || !bridge_buses(uint32_t(final_index), low, high) || high > upper)
        return PathMatch::Unknown;
    if (final == rid(target)) return PathMatch::Yes;
    if (target.bus < low || target.bus > high) return PathMatch::No;
    // Prove the target actually descends from this bridge, rather than treating
    // every function inside a possibly overlapping subordinate range as a match.
    bus = target.bus;
    bool visited[256]{};
    for (uint32_t guard = 0; guard < 32; ++guard) {
        if (visited[bus]) return PathMatch::Unknown;
        visited[bus] = true;
        int32_t parent = -1;
        for (uint32_t i = 0; i < pci::count(); ++i) {
            const auto* d = pci::get(i);
            uint8_t sec, sub;
            if (d->segment != path.segment || !bridge_buses(i, sec, sub) || sec != bus || target.bus > sub)
                continue;
            if (parent >= 0) return PathMatch::Unknown;
            parent = int32_t(i);
        }
        if (parent < 0) return PathMatch::Unknown;
        if (parent == final_index) return PathMatch::Yes;
        bus = pci::get(uint32_t(parent))->bus;
    }
    return PathMatch::Unknown;
}

Report report_device(uint32_t index) {
    Report r{};
    r.firmware = firmware_info();
    const auto* d = pci::get(index);
    uint32_t id;
    if (!d || pci::config_read(index, 0, 4, id) != pci::ConfigResult::Ok) {
        r.match = Match::InvalidDevice; r.constraints_unknown = true; return r;
    }
    r.segment = d->segment; r.requester = rid(*d);
    if (r.firmware.state != FirmwareState::Valid) {
        r.constraints_unknown = true;
        return r;
    }
    bool uncertain = topo.incomplete;
    uint16_t explicit_count = 0, default_count = 0;
    Scope matched_scope = Scope::None;
    if (r.firmware.source == Source::IntelDmar) {
        // Explicit DRHD scopes take precedence over INCLUDE_PCI_ALL for the same segment.
        for (uint16_t u = 0; u < topo.unit_count; ++u) {
            const auto& unit = topo.units[u];
            if (unit.segment != r.segment) continue;
            uncertain |= unit.incomplete;
            if (unit.all) ++default_count;
            bool match = false;
            Scope scope = Scope::None;
            for (uint16_t p = 0; p < topo.path_count; ++p) {
                const auto& path = topo.paths[p];
                if (path.unit != u) continue;
                auto m = path_matches(path, *d);
                uncertain |= m == PathMatch::Unknown;
                if (m == PathMatch::Yes) {
                    match = true;
                    if (scope != Scope::Endpoint) scope = path.type == 1 ? Scope::Endpoint : Scope::Bridge;
                }
            }
            if (match && !unit.all) { ++explicit_count; matched_scope = scope; }
        }
        for (uint16_t p = 0; p < topo.path_count; ++p) {
            const auto& path = topo.paths[p];
            if (path.unit != kReserved) continue;
            auto m = path_matches(path, *d);
            r.reserved_constraints |= m == PathMatch::Yes;
            r.constraints_unknown |= m == PathMatch::Unknown;
        }
        if (default_count > 1) uncertain = true;
        r.matching_units = explicit_count ? explicit_count : default_count;
        r.scope = explicit_count ? matched_scope : default_count ? Scope::SegmentDefault : Scope::None;
    } else if (r.firmware.source == Source::AmdIvrs) {
        r.constraints_unknown = topo.ivmd;
        for (uint16_t u = 0; u < topo.unit_count; ++u) {
            const auto& unit = topo.units[u];
            if (unit.segment != r.segment) continue;
            // IVRS may repeat a physical unit in successive IVHD formats.
            // Use highest described format for the same identity, never infer
            // that conflicting descriptions represent a valid translation.
            bool shadowed = false;
            for (uint16_t v = 0; v < topo.unit_count; ++v) {
                if (v == u) continue;
                const auto& peer = topo.units[v];
                if (peer.segment != unit.segment) continue;
                if (peer.iommu_id == unit.iommu_id || peer.identity == unit.identity) {
                    if (peer.identity != unit.identity || peer.iommu_id != unit.iommu_id || peer.type == unit.type)
                        uncertain = true;
                    else if (peer.type > unit.type) shadowed = true;
                }
            }
            if (shadowed) continue;
            uncertain |= unit.incomplete;
            bool match = false;
            Scope scope = Scope::None;
            for (uint16_t e = 0; e < topo.range_count; ++e) {
                const auto& entry = topo.ranges[e];
                if (entry.unit != u || r.requester < entry.first || r.requester > entry.last) continue;
                match = true;
                uncertain |= entry.uncertain;
                if (!entry.all) scope = entry.first == entry.last ? Scope::Endpoint : Scope::RequesterRange;
                else if (scope == Scope::None) scope = Scope::SegmentDefault;
            }
            if (match) { ++r.matching_units; r.scope = scope; }
        }
    }
    if (uncertain || r.matching_units > 1) {
        r.match = Match::Ambiguous; r.scope = Scope::None; r.constraints_unknown = true;
    } else if (r.matching_units == 1) r.match = Match::Described;
    else r.match = Match::NotDescribed;
    return r;
}

void fix_checksum(uint8_t* p, size_t n) {
    p[9] = 0;
    uint8_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum = uint8_t(sum + p[i]);
    p[9] = uint8_t(0 - sum);
}
bool parser_selftest() {
    // Synthetic parser-only tables, independent of actual firmware/PCI state.
    // Neither table represents a present unit or grants a requester access.
    Topology t{};
    uint8_t dmar[72]{};
    mem::copy(dmar, "DMAR", 4); dmar[4] = sizeof(dmar); dmar[36] = 47;
    dmar[50] = 24; dmar[54] = 3; dmar[59] = 0xFE; // unit identity 0xFE000000, segment 3
    dmar[64] = 1; dmar[65] = 8; dmar[69] = 0x21; dmar[70] = 4; dmar[71] = 1;
    fix_checksum(dmar, sizeof(dmar));
    if (!parse_dmar(t, dmar, sizeof(dmar)) || t.width != 48 || t.unit_count != 1 ||
        t.path_count != 1 || t.units[0].segment != 3 || t.paths[0].devfn[0] != 33) return false;
    t = {};
    dmar[65] = 7; fix_checksum(dmar, sizeof(dmar)); // malformed odd path length
    if (parse_dmar(t, dmar, sizeof(dmar))) return false;
    t = {};
    dmar[65] = 8; // checksum now invalid
    if (parse_dmar(t, dmar, sizeof(dmar))) return false;
    uint8_t duplicate[80]{};
    mem::copy(duplicate, "DMAR", 4); duplicate[4] = sizeof(duplicate); duplicate[36] = 47;
    duplicate[50] = 16; duplicate[52] = 1; duplicate[59] = 0xFE;
    duplicate[66] = 16; duplicate[75] = 0xFD; // explicit DRHD after segment INCLUDE_ALL
    fix_checksum(duplicate, sizeof(duplicate));
    t = {};
    if (!parse_dmar(t, duplicate, sizeof(duplicate)) ||
        t.unit_count != 2 || !t.units[0].incomplete || !t.units[1].incomplete) return false;
    uint8_t ivrs[84]{};
    mem::copy(ivrs, "IVRS", 4); ivrs[4] = sizeof(ivrs); ivrs[37] = 48;
    ivrs[48] = 0x10; ivrs[50] = 36; ivrs[52] = 3; ivrs[59] = 0xFE; ivrs[64] = 2;
    ivrs[72] = 0x02; ivrs[73] = 0x10; ivrs[74] = 0x20;
    ivrs[76] = 0x03; ivrs[77] = 0x20; ivrs[78] = 0x30;
    ivrs[80] = 0x04; ivrs[81] = 0x40; ivrs[82] = 0x30;
    fix_checksum(ivrs, sizeof(ivrs));
    t = {};
    if (!parse_ivrs(t, ivrs, sizeof(ivrs)) || t.width != 48 || t.unit_count != 1 ||
        t.range_count != 2 || t.units[0].segment != 2 ||
        t.ranges[0].first != 0x2010 || t.ranges[1].first != 0x3020 || t.ranges[1].last != 0x3040) return false;
    t = {};
    ivrs[80] = 0x03; fix_checksum(ivrs, sizeof(ivrs)); // unclosed range
    if (parse_ivrs(t, ivrs, sizeof(ivrs))) return false;
    t = {};
    ivrs[50] = 0; fix_checksum(ivrs, sizeof(ivrs)); // zero-length block
    return !parse_ivrs(t, ivrs, sizeof(ivrs));
}
} // namespace

bool acpi_init(void* rsdp_ptr, uint64_t hhdm, MadtInfo& out) {
    // A successfully parsed boot inventory is never replaced while trusted
    // kernel consumers might hold its copy contract.
    if (mcfg_sealed) return false;
    deadline::arch::publish_hpet({}, false);
    root_complete = dmar_seen = ivrs_seen = topology_invalid = false;
    topo = {};
    s0_idle = system_facts::Fact::Unknown;
    mcfg_state = acpi_mcfg::State::Unknown;
    mem::set(mcfg_snapshot.bytes, 0, sizeof(mcfg_snapshot.bytes));
    if (!rsdp_ptr) return false;
    // Limine base revision 3 hands over a physical address; older ones a virtual one.
    uint64_t addr = reinterpret_cast<uint64_t>(rsdp_ptr);
    uint64_t phys = addr >= hhdm ? addr - hhdm : addr;
    auto* rsdp = static_cast<const Rsdp*>(map_span(phys, 20, hhdm));
    if (!rsdp || mem::compare(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, 20)) return false;
    bool extended_valid = true, xsdt = false;
    uint64_t root_phys = rsdp->rsdt;
    if (rsdp->revision >= 2) {
        auto* ext = static_cast<const Rsdp*>(map_span(phys, sizeof(Rsdp), hhdm));
        if (!ext || ext->length < sizeof(Rsdp) || ext->length > kPage) extended_valid = false;
        else {
            uint32_t bytes = ext->length;
            auto* full = static_cast<const Rsdp*>(map_span(phys, bytes, hhdm));
            extended_valid = full && full->length == bytes && checksum_ok(full, bytes);
            if (extended_valid && full->xsdt) { xsdt = true; root_phys = full->xsdt; }
        }
    }
    // A broken optional extended RSDP may still have a verified legacy RSDT
    // for ordinary boot, but cannot establish complete DMA topology.
    const SdtHeader* root = map_sdt(root_phys, hhdm, map_header(root_phys, hhdm));
    uint32_t stride = xsdt ? 8 : 4;
    if (!root || !sig(root->signature, xsdt ? "XSDT" : "RSDT") ||
        (root->length - sizeof(SdtHeader)) % stride) return false;
    size_t entries = (root->length - sizeof(SdtHeader)) / stride;
    root_complete = extended_valid && entries <= kMaxRootEntries;
    if (entries > kMaxRootEntries) entries = kMaxRootEntries;
    auto* list = reinterpret_cast<const uint8_t*>(root) + sizeof(SdtHeader);
    bool madt = false, fadt_seen = false, hpet_seen = false, hpet_valid = true;
    bool mcfg_seen = false, mcfg_duplicate = false;
    deadline::arch::HpetDescription hpet{};
    uint32_t child_bytes = 0;
    for (size_t i = 0; i < entries; ++i) {
        uint64_t table_phys = xsdt ? u64(list + i * stride) : u32(list + i * stride);
        const SdtHeader* head = map_header(table_phys, hhdm);
        if (!head) { root_complete = false; continue; }
        bool dmar = sig(head->signature, "DMAR"), ivrs = sig(head->signature, "IVRS");
        const bool mcfg = sig(head->signature, "MCFG");
        if (mcfg) {
            mcfg_duplicate |= mcfg_seen;
            mcfg_seen = true;
        }
        if ((dmar && dmar_seen) || (ivrs && ivrs_seen)) topology_invalid = true;
        dmar_seen |= dmar; ivrs_seen |= ivrs;
        // Limit the aggregate work on unneeded optional firmware tables; never
        // let optional exhaustion prevent ordinary MADT/MCFG discovery.
        bool essential = sig(head->signature, "APIC") || sig(head->signature, "MCFG");
        if (!essential && head->length > kMaxChildBytes - child_bytes) {
            root_complete = false;
            topology_invalid |= dmar || ivrs;
            continue;
        }
        if (!essential) child_bytes += head->length;
        const SdtHeader* h = map_sdt(table_phys, hhdm, head);
        if (!h) {
            root_complete = false;
            topology_invalid |= dmar || ivrs;
            if (mcfg) mcfg_state = acpi_mcfg::State::Invalid;
            continue;
        }
        if (mcfg && !sig(h->signature, "MCFG")) mcfg_state = acpi_mcfg::State::Invalid;
        if (sig(h->signature, "APIC") && !madt) {
            MadtInfo parsed{};
            if (parse_madt(reinterpret_cast<const Madt*>(h), parsed)) { out = parsed; madt = true; }
        } else if (sig(h->signature, "MCFG")) {
            // Keep ordinary PCI parsing unchanged. Copy only the actual
            // checked compatible table, before firmware/boot reclamation.
            if (!mcfg || !mcfg_seen) {
                // Inconsistent header/full-table observation cannot
                // establish uniqueness or a stable vendor snapshot.
                mcfg_state = acpi_mcfg::State::Invalid;
            } else if (!mcfg_duplicate && mcfg_state != acpi_mcfg::State::Invalid) {
                auto* data = reinterpret_cast<const uint8_t*>(h);
                mcfg_state = classify_mcfg(data, h->length);
                if (mcfg_state == acpi_mcfg::State::Ready)
                    mem::copy(mcfg_snapshot.bytes, data, sizeof(mcfg_snapshot.bytes));
            }
            if (!parse_mcfg(h)) root_complete = false;
        } else if (sig(h->signature,"FACP")) {
            s0_idle = fadt_seen ? system_facts::Fact::Unknown :
                system_facts::parse_fadt(reinterpret_cast<const uint8_t*>(h),h->length);
            fadt_seen = true;
        } else if (sig(h->signature, "HPET")) {
            if (hpet_seen || !deadline::arch::parse_hpet(reinterpret_cast<const uint8_t*>(h), h->length, hpet))
                hpet_valid = false;
            hpet_seen = true;
        } else if (dmar || ivrs) {
            // Multiple or conflicting descriptions are never interpreted as
            // a unique topology; leave ordinary boot and remapping state alone.
            if (!topology_invalid && !(dmar_seen && ivrs_seen)) {
                auto* data = reinterpret_cast<const uint8_t*>(h);
                if (!(dmar ? parse_dmar(topo, data, h->length) : parse_ivrs(topo, data, h->length)))
                    topology_invalid = true;
            }
        }
    }
    seal_mcfg(mcfg_seen, mcfg_duplicate);
    deadline::arch::publish_hpet(hpet, root_complete && hpet_valid);
    return madt && out.ioapic_count > 0;
}
} // namespace neko::arch

namespace neko::acpi_mcfg {
State state() {
    if (!arch::mcfg_sealed) return State::Unknown;
    State result = arch::mcfg_state;
    if (result == State::Ready && !arch::mcfg_matches_boot()) return State::Invalid;
    return result;
}
bool copy(Table& out) {
    if (state() != State::Ready) return false;
    mem::copy(out.bytes, arch::mcfg_snapshot.bytes, sizeof(out.bytes));
    return true;
}
bool selftest() {
    if (!arch::mcfg_classifier_check()) return false;
    Table actual{};
    mem::set(actual.bytes, 0x5a, sizeof(actual.bytes));
    if (state() == State::Ready)
        return copy(actual) && arch::classify_mcfg(actual.bytes, sizeof(actual.bytes)) == State::Ready &&
               mem::compare(actual.bytes, arch::mcfg_snapshot.bytes, sizeof(actual.bytes)) == 0;
    if (copy(actual)) return false;
    for (auto byte : actual.bytes) if (byte != 0x5a) return false;
    return true;
}
} // namespace neko::acpi_mcfg

namespace neko::dma_topology {
FirmwareInfo firmware() { return arch::firmware_info(); }
Report query(uint32_t pci_index) { return arch::report_device(pci_index); }
bool selftest() { return arch::parser_selftest(); }
} // namespace neko::dma_topology

namespace neko::system_facts {
Fact low_power_s0() { return arch::root_complete ? arch::s0_idle : Fact::Unknown; }
bool acpi_inventory_complete() { return arch::root_complete; }
}
