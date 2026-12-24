// Bounded read-only probes of uniquely identified PCI device MMIO apertures.
// No DMA setup, memory decode changes, cache aliases to HHDM, or register writes.
#include <neko/runtime.hpp>
#include "bridge.h"
#include "port.h"
#include "mmio.h"

using namespace neko;

namespace {
constexpr uint64_t kPage = pmm::kPageSize, kMaxProbeBytes = 16 * kPage;
constexpr uint32_t kMaxMappings = 64;
struct Mapping {
    const void* address;
    uint64_t length, virt, phys, bytes;
    bool quarantined;
};
Mapping mappings[kMaxMappings]{};
uint64_t next = vmm::kIoProbeBase;
sync::Mutex lock{};

bool supported(const pci::Device& d) {
    return d.header_type == 0 && d.vendor_id == 0x10de &&
           neko_nv_match(d.class_code, d.subclass, d.vendor_id, d.device_id,
                         d.subsystem_vendor, d.subsystem_id);
}

bool is_fixture(const pci::Device& d) {
    // Explicit QEMU pci-testdev fixture; never accepted by public probe API.
    return d.header_type == 0 && d.vendor_id == 0x1b36 && d.device_id == 0x0005;
}

bool live_bar(uint32_t index, uint32_t bar, bool fixture) {
    using R = pci::ConfigResult;
    const pci::Device* d = pci::get(index);
    if (!d || d->header_type != 0 || bar >= 6 || !d->bar_address[bar] ||
        !d->bar_size[bar] || (d->bar_flags[bar] & pci::kBarIo)) return false;
    uint32_t command, low;
    if (pci::config_read(index, 4, 2, command) != R::Ok ||
        (!fixture && !(command & 2)) ||
        pci::config_read(index, 0x10 + bar * 4, 4, low) != R::Ok ||
        (low & 1)) return false;
    uint64_t base = low & ~0xFu;
    const auto type = (low >> 1) & 3;
    if (type == 2) {
        uint32_t high;
        if (!(d->bar_flags[bar] & pci::kBar64) || bar >= 5 ||
            pci::config_read(index, 0x14 + bar * 4, 4, high) != R::Ok) return false;
        base |= uint64_t(high) << 32;
    } else if (type != 0 || (d->bar_flags[bar] & pci::kBar64)) return false;
    return base == d->bar_address[bar] && bool(low & 8) == bool(d->bar_flags[bar] & pci::kBarPrefetchable);
}

bool unique_bar(uint64_t start, uint64_t bytes, bool fixture) {
    if (!start || !bytes || bytes > ~uint64_t(0) - start) return false;
    uint64_t limit = start + bytes;
    uint32_t matches = 0;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        for (uint32_t bar = 0; bar < 6; ++bar) {
            uint64_t base = d->bar_address[bar], size = d->bar_size[bar];
            if (!base || !size || (d->bar_flags[bar] & pci::kBarIo)) continue;
            if (size > ~uint64_t(0) - base) return false;
            if (start >= base + size || base >= limit) continue;
            // A request straddling or ambiguously overlapping another aperture
            // fails, including partial physical-page overlap at either edge.
            if (start < base || limit > base + size ||
                (fixture ? !is_fixture(*d) : !supported(*d)) ||
                !live_bar(i, bar, fixture)) return false;
            ++matches;
        }
    }
    return matches == 1;
}

bool aligned_request(uint64_t phys, uint64_t size, uint64_t& base, uint64_t& bytes) {
    if (!phys || !size || size > kMaxProbeBytes || size > ~uint64_t(0) - phys) return false;
    base = phys & ~(kPage - 1);
    uint64_t offset = phys - base;
    if (size > kMaxProbeBytes - offset) return false;
    bytes = (size + offset + kPage - 1) & ~(kPage - 1);
    return bytes <= kMaxProbeBytes && bytes <= ~uint64_t(0) - base;
}

const void* probe_map(uint64_t phys, uint64_t size, bool fixture) {
    if (!neko_nv_can_sleep()) return nullptr;
    uint64_t base, bytes;
    if (!aligned_request(phys, size, base, bytes)) return nullptr;
    sync::MutexGuard guard(lock);
    if (!unique_bar(base, bytes, fixture)) return nullptr;
    Mapping* record = nullptr;
    for (auto& m : mappings)
        if (!m.address && !m.quarantined) { record = &m; break; }
    if (!record || next >= vmm::kIoProbeEnd || bytes + kPage > vmm::kIoProbeEnd - next) return nullptr;
    // Consume VA before attempting the mapping, so no stale alias can be
    // revived even if page-table rollback cannot complete on every CPU.
    uint64_t virt = next;
    next += bytes + kPage;
    if (!vmm::map_io_probe_ro(virt, base, bytes)) return nullptr;
    const void* addr = reinterpret_cast<const void*>(virt + (phys - base));
    *record = {addr, size, virt, base, bytes, false};
    if (!unique_bar(base, bytes, fixture)) {
        // The inventory is static but the live BAR must still match before publishing.
        if (vmm::unmap_io_probe_ro(virt, base, bytes)) *record = {};
        else record->quarantined = true;
        return nullptr;
    }
    return addr;
}

int probe_lifecycle(uint64_t phys, bool fixture) {
    // Use an unaligned, tiny request to exercise rounded page containment and
    // exact original byte-length bookkeeping without accessing any registers.
    constexpr uint64_t off = 4, size = 12;
    const void* first = probe_map(phys + off, size, fixture);
    if (!first) return 0;
    uint64_t va = reinterpret_cast<uint64_t>(first);
    bool ok = (va & (kPage - 1)) == off &&
              vmm::translate(va) == phys + off &&
              vmm::is_io_probe_ro(va - off, phys, kPage) &&
              vmm::translate(va - off + kPage) == ~uint64_t(0) &&
              !neko_nv_mmio_probe_unmap(first, size + 1) &&
              !neko_nv_mmio_probe_unmap(reinterpret_cast<const void*>(va + 1), size) &&
              neko_nv_mmio_check_abi(phys, first, size) &&
              vmm::is_io_probe_ro(va - off, phys, kPage);
    if (!neko_nv_mmio_probe_unmap(first, size)) return 0;
    if (!ok || vmm::translate(va) != ~uint64_t(0) ||
        neko_nv_mmio_probe_unmap(first, size)) return 0;
    const void* second = probe_map(phys + off, size, fixture);
    if (!second) return 0;
    uint64_t va2 = reinterpret_cast<uint64_t>(second);
    ok = second != first && vmm::translate(va2) == phys + off &&
         vmm::is_io_probe_ro(va2 - off, phys, kPage) &&
         vmm::translate(va) == ~uint64_t(0);
    return neko_nv_mmio_probe_unmap(second, size) && ok && vmm::translate(va2) == ~uint64_t(0) &&
           vmm::translate(reinterpret_cast<uint64_t>(pmm::phys_to_virt(phys))) == ~uint64_t(0);
}
} // namespace

extern "C" const void* neko_nv_mmio_probe_map(uint64_t phys, uint64_t size) {
    return probe_map(phys, size, false);
}

extern "C" int neko_nv_mmio_probe_unmap(const void* ptr, uint64_t size) {
    if (!ptr || !size || !neko_nv_can_sleep()) return 0;
    sync::MutexGuard guard(lock);
    for (auto& m : mappings) {
        if (m.address != ptr || m.quarantined || m.length != size) continue;
        if (!vmm::unmap_io_probe_ro(m.virt, m.phys, m.bytes)) {
            m.quarantined = true;
            neko_nv_log("[nvidia] MMIO probe teardown failed; alias quarantined\n");
            return 0;
        }
        m = {};
        return 1;
    }
    return 0;
}

extern "C" int neko_nv_mmio_check(int require_fixture) {
    if (!neko_nv_can_sleep() ||
        neko_nv_mmio_probe_map(0, kPage) || neko_nv_mmio_probe_map(1, 0) ||
        neko_nv_mmio_probe_map(~uint64_t(0) - 1, 4) ||
        neko_nv_mmio_probe_map(1, kMaxProbeBytes + 1) ||
        neko_nv_mmio_probe_unmap(nullptr, kPage) ||
        neko_nv_mmio_probe_unmap(reinterpret_cast<const void*>(uintptr_t(1)), kPage) ||
        !neko_nv_mmio_check_abi(0, nullptr, 0)) return 0;
    if (!require_fixture) return 1;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (!is_fixture(*d)) continue;
        for (uint32_t bar = 0; bar < 6; ++bar) {
            uint64_t phys = d->bar_address[bar];
            if (!phys || (phys & (kPage - 1)) || d->bar_size[bar] < kPage ||
                (d->bar_flags[bar] & pci::kBarIo) || !unique_bar(phys, kPage, true)) continue;
            if (neko_nv_mmio_probe_map(phys, kPage)) return 0;
            if (!probe_lifecycle(phys, true)) return 0;
            neko_nv_log("[nvidia] QEMU PCI fixture UC/RO/NX MMIO mapping and teardown verified\n");
            return 1;
        }
    }
    return 0; // require fixture means absent/unmappable fixture is a failed test
}
