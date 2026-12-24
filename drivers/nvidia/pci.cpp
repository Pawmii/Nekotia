// Read-only PCI ownership boundary for portable NVIDIA RM. Configuration writes
// remain unavailable until the native GPU attach/teardown owns the device;
// enabling DMA, changing BARs, resetting the function or routing MSI before
// then can break other devices or leave hardware running after a failed attach.
#include <neko/runtime.hpp>
#include "bridge.h"
#include "pci.h"
#include "irq.h"

using namespace neko;

namespace {
bool supported(const pci::Device& d) {
    return d.header_type == 0 && d.vendor_id == 0x10de &&
           neko_nv_match(d.class_code, d.subclass, d.vendor_id, d.device_id,
                         d.subsystem_vendor, d.subsystem_id);
}

int32_t index_of(void* handle) {
    if (!handle) return -1;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d == handle && supported(*d)) return int32_t(i);
    }
    return -1;
}

NekoNvPciResult result(pci::ConfigResult r) {
    switch (r) {
        case pci::ConfigResult::Ok: return NEKO_NV_PCI_OK;
        case pci::ConfigResult::InvalidDevice: return NEKO_NV_PCI_INVALID_DEVICE;
        case pci::ConfigResult::InvalidArgument: return NEKO_NV_PCI_INVALID_ARGUMENT;
        case pci::ConfigResult::Unsupported: return NEKO_NV_PCI_UNSUPPORTED;
        case pci::ConfigResult::Gone: return NEKO_NV_PCI_GONE;
        case pci::ConfigResult::IoError: return NEKO_NV_PCI_IO;
        case pci::ConfigResult::Reserved: return NEKO_NV_PCI_NOT_READY;
    }
    return NEKO_NV_PCI_IO;
}
}

extern "C" void* neko_nv_pci_open(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                                    uint16_t* vendor, uint16_t* device) {
    if (vendor) *vendor = 0xFFFF;
    if (device) *device = 0xFFFF;
    if (domain > 0xFFFF || slot >= 32 || function >= 8) return nullptr;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d->segment != domain || d->bus != bus || d->device != slot || d->function != function)
            continue;
        if (!supported(*d)) return nullptr;
        uint32_t id;
        if (pci::config_read(i, 0, 4, id) != pci::ConfigResult::Ok ||
            id != (uint32_t(d->device_id) << 16 | d->vendor_id))
            return nullptr;
        if (vendor) *vendor = d->vendor_id;
        if (device) *device = d->device_id;
        return const_cast<pci::Device*>(d);
    }
    return nullptr;
}

extern "C" NekoNvPciResult neko_nv_pci_read(void* handle, uint32_t off, uint32_t width, uint32_t* value) {
    if (!value) return NEKO_NV_PCI_INVALID_ARGUMENT;
    *value = 0xFFFFFFFF;
    int32_t index = index_of(handle);
    if (index < 0) return NEKO_NV_PCI_INVALID_DEVICE;
    return result(pci::config_read(uint32_t(index), off, width, *value));
}

extern "C" NekoNvPciResult neko_nv_pci_write(void* handle, uint32_t off, uint32_t width, uint32_t value) {
    int32_t index = index_of(handle);
    if (index < 0) return NEKO_NV_PCI_INVALID_DEVICE;
    if ((width != 1 && width != 2 && width != 4) || (off & (width - 1)) ||
        (width == 1 && value > 0xFF) || (width == 2 && value > 0xFFFF))
        return NEKO_NV_PCI_INVALID_ARGUMENT;
    uint32_t limit = pci::config_size(uint32_t(index));
    if (width > limit || off > limit - width) return NEKO_NV_PCI_UNSUPPORTED;
    uint32_t id;
    auto r = result(pci::config_read(uint32_t(index), 0, 4, id));
    if (r != NEKO_NV_PCI_OK) return r;
    // There is no RM device owner yet. A valid write request is not success.
    return NEKO_NV_PCI_NOT_READY;
}

namespace {
static_assert(uint32_t(pci::kBar64) == NEKO_NV_PCI_BAR_64);
static_assert(uint32_t(pci::kBarPrefetchable) == NEKO_NV_PCI_BAR_PREFETCH);

bool unique_aperture(uint32_t index, uint32_t slot, uint64_t address, uint64_t size) {
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        for (uint32_t b = 0; b < 6; ++b) {
            if (i == index && b == slot) continue;
            uint64_t base = d->bar_address[b], length = d->bar_size[b];
            if (!base || !length || (d->bar_flags[b] & pci::kBarIo)) continue;
            if (length > ~uint64_t(0) - base) return false;
            if (address < base + length && base < address + size) return false;
        }
    }
    return true;
}
} // namespace

extern "C" NekoNvPciResult neko_nv_pci_snapshot(uint32_t index, NekoNvPciSnapshot* out) {
    if (!out) return NEKO_NV_PCI_INVALID_ARGUMENT;
    *out = {};
    const auto* d = pci::get(index);
    if (!d || !supported(*d)) return NEKO_NV_PCI_INVALID_DEVICE;
    NekoNvPciSnapshot snap{};
    snap.index = index;
    snap.domain = d->segment;
    snap.vendor = d->vendor_id;
    snap.device = d->device_id;
    snap.subsystem_vendor = d->subsystem_vendor;
    snap.subsystem_device = d->subsystem_id;
    snap.bus = d->bus;
    snap.slot = d->device;
    snap.function = d->function;
    snap.class_code = d->class_code;
    snap.subclass = d->subclass;
    snap.prog_if = d->prog_if;
    snap.revision = d->revision;
    snap.irq_line = d->irq_line;
    snap.irq_pin = d->irq_pin;
    for (uint32_t n = 0; n < 16; ++n) {
        auto r = result(pci::config_read(index, n * 4, 4, snap.config[n]));
        if (r != NEKO_NV_PCI_OK) return r;
    }
    if (snap.config[0] != (uint32_t(snap.device) << 16 | snap.vendor) ||
        snap.config[2] != (uint32_t(snap.class_code) << 24 | uint32_t(snap.subclass) << 16 |
                          uint32_t(snap.prog_if) << 8 | snap.revision) ||
        ((snap.config[3] >> 16) & 0x7F) != 0 ||
        snap.config[11] != (uint32_t(snap.subsystem_device) << 16 | snap.subsystem_vendor) ||
        uint16_t(snap.config[15]) != uint16_t(uint16_t(snap.irq_pin) << 8 | snap.irq_line))
        return NEKO_NV_PCI_GONE;

    uint32_t count = 0;
    for (uint32_t b = 0; b < 6; ++b) {
        uint64_t address = d->bar_address[b], size = d->bar_size[b];
        uint32_t f = d->bar_flags[b], raw = snap.config[4 + b];
        if (!size) {
            // Unimplemented or upper half entries have no independent resource.
            if (address || f) return NEKO_NV_PCI_IO;
            continue;
        }
        if (f & pci::kBarIo) {
            if (!(raw & 1) || address != (raw & ~3u)) return NEKO_NV_PCI_GONE;
            continue;
        }
        if (!address || address >= (1ull << 52) || size > (1ull << 52) - address ||
            size < pmm::kPageSize || (size & (size - 1)) || (address & (size - 1)) ||
            (f & ~(pci::kBar64 | pci::kBarPrefetchable)) || (raw & 1) ||
            bool(raw & 8) != bool(f & pci::kBarPrefetchable))
            return NEKO_NV_PCI_UNSUPPORTED;
        uint32_t raw_type = (raw >> 1) & 3;
        uint64_t live_base = raw & ~0xFu;
        if (f & pci::kBar64) {
            if (raw_type != 2 || b >= 5 || d->bar_size[b + 1] || d->bar_address[b + 1] || d->bar_flags[b + 1])
                return NEKO_NV_PCI_UNSUPPORTED;
            live_base |= uint64_t(snap.config[5 + b]) << 32;
        } else if (raw_type != 0 || address >= (1ull << 32) || size > (1ull << 32) - address) return NEKO_NV_PCI_UNSUPPORTED;
        if (live_base != address) return NEKO_NV_PCI_GONE;
        if (count >= 3 || !unique_aperture(index, b, address, size)) return NEKO_NV_PCI_UNSUPPORTED;
        snap.bars[count++] = {address, size, b, f};
        if (f & pci::kBar64) ++b;
    }
    // Upstream Linux selects REG then FB and IMEM from the first three valid
    // memory resources. For this target the real BOOT42 probe used BAR0 REG.
    if (count != 3 || snap.bars[0].slot != 0) return NEKO_NV_PCI_UNSUPPORTED;
    snap.handle = neko_nv_pci_open(snap.domain, snap.bus, snap.slot, snap.function, nullptr, nullptr);
    if (!snap.handle) return NEKO_NV_PCI_GONE;
    *out = snap;
    return NEKO_NV_PCI_OK;
}

namespace {
using RR = pci::ReservationResult;
using RP = pci::ReservationPurpose;
static_assert(uint32_t(RR::Reserved) == NEKO_NV_RES_RESERVED);
static_assert(uint32_t(RR::Stale) == NEKO_NV_RES_STALE);
}

extern "C" NekoNvPciReservationStatus neko_nv_pci_reserve_preattach(uint32_t index, void* handle,
                                                                     const void* owner, uint64_t* token) {
    if (!token) return NEKO_NV_RES_INVALID;
    *token = 0;
    int32_t live = index_of(handle);
    if (live < 0 || uint32_t(live) != index || pci::get(index)->device_id != 0x2504)
        return NEKO_NV_RES_INVALID;
    return static_cast<NekoNvPciReservationStatus>(pci::reserve(index, owner, RP::Preattach, *token));
}

extern "C" int neko_nv_pci_reservation_current(uint32_t index, const void* owner, uint64_t token) {
    return pci::reservation_current(index, owner, RP::Preattach, token);
}

extern "C" int neko_nv_pci_release_preattach(uint32_t index, const void* owner, uint64_t token) {
    return pci::release_reservation(index, owner, RP::Preattach, token);
}

extern "C" int neko_nv_pci_reservation_check(int profile) {
    if (profile < 0 || profile > 2) return 0;
    uint8_t owner = 0, stranger = 0;
    bool legacy = false;
    uint32_t fixture = pci::kMaxDevices;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (pci::reservation_purpose(i) == RP::LegacyProbe) {
            uint64_t token = 9;
            if (pci::reserve(i, &owner, RP::LegacyProbe, token) != RR::Busy || token ||
                pci::release_reservation(i, &owner, RP::LegacyProbe, 1)) return 0;
            legacy = true;
        }
        if (d->vendor_id == 0x1b36 && d->device_id == 0x0005) fixture = i;
    }
    // Must observe a real existing PCI probe reservation, not build a fake
    // GPU/device. Fixture profile requires actual unbound QEMU testdev.
    if (!legacy || fixture >= pci::count() || pci::reservation_purpose(fixture) != RP::None) return 0;
    uint64_t token = 0, duplicate = 7;
    // Check the real fixture Command register independently of reserve()'s
    // reason. Some UEFI firmware enables BME on an otherwise unbound fixture;
    // this is a safety refusal, never a successful reservation.
    uint32_t initial_command = 0;
    if (profile && pci::config_read(fixture, 4, 2, initial_command) != pci::ConfigResult::Ok)
        return 0;
    auto r = pci::reserve(fixture, &owner, RP::Preattach, token);
    if (!profile) {
        // Stock VGA has a display; disjoint CPU memory does not prove scanout
        // ownership. An actual preattach grant would be an unsafe failure.
        if (r == RR::Reserved) {
            pci::release_reservation(fixture, &owner, RP::Preattach, token);
            return 0;
        }
        if (token || (r != RR::ActiveDisplay && r != RR::UnknownDisplay)) return 0;
        term::write("[nvidia] active/unknown display prevents PCI preattach reservation\n");
        // A software legacy reservation on this unclaimed fixture tests the
        // generic registry lifetime only. No legacy probe/hardware access.
        if (pci::reserve(fixture, &owner, RP::LegacyProbe, token) != RR::Reserved || !token)
            return 0;
        bool valid = pci::reservation_current(fixture, &owner, RP::LegacyProbe, token) &&
            pci::reserve(fixture, &owner, RP::LegacyProbe, duplicate) == RR::Busy && !duplicate &&
            !pci::release_reservation(fixture, &stranger, RP::LegacyProbe, token) &&
            !pci::release_reservation(fixture, &owner, RP::Preattach, token);
        uint64_t first = token;
        if (!pci::release_reservation(fixture, &owner, RP::LegacyProbe, token) || !valid ||
            pci::reservation_current(fixture, &owner, RP::LegacyProbe, token)) return 0;
        if (pci::reserve(fixture, &owner, RP::LegacyProbe, token) != RR::Reserved) return 0;
        valid = token != first && !pci::release_reservation(fixture, &owner, RP::LegacyProbe, first);
        return pci::release_reservation(fixture, &owner, RP::LegacyProbe, token) && valid;
    }
    if (profile == 2) {
        // This separate profile requires measured firmware-active DMA denial.
        // A quiescent fixture belongs to the positive profile, not this one.
        if (r == RR::Reserved) {
            pci::release_reservation(fixture, &owner, RP::Preattach, token);
            return 0;
        }
        uint32_t after = 0;
        if (!(initial_command & 4) || r != RR::ActiveDma || token ||
            pci::reservation_purpose(fixture) != RP::None ||
            pci::config_read(fixture, 4, 2, after) != pci::ConfigResult::Ok ||
            after != initial_command)
            return 0;
        term::write("[nvidia] headless fixture PCI Command ");
        term::write_hex(initial_command);
        term::write(": firmware BME set; preattach denied, command unchanged\n");
        term::write("[nvidia] headless fixture firmware BME set; preattach denied, command unchanged\n");
        return 1;
    }
    if (r != RR::Reserved || !token || (initial_command & 4)) {
        if (r == RR::Reserved && token)
            pci::release_reservation(fixture, &owner, RP::Preattach, token);
        term::write("[nvidia] headless fixture reservation denied, reason ");
        term::write_udec(uint32_t(r)); term::write("\n");
        return 0;
    }
    // Genuine headless/quiescent fixture: protected reservation permits only
    // read-only observation. The guarded mutation request is rejected before IO.
    uint32_t command = 0, after = 0;
    bool valid = pci::reservation_current(fixture, &owner, RP::Preattach, token) &&
        pci::reserve(fixture, &stranger, RP::LegacyProbe, duplicate) == RR::Busy && !duplicate &&
        !pci::release_reservation(fixture, &stranger, RP::Preattach, token) &&
        pci::config_read(fixture, 4, 2, command) == pci::ConfigResult::Ok &&
        command == initial_command &&
        pci::config_write(fixture, 4, 2, command) == pci::ConfigResult::Reserved &&
        !pci::map_bar(fixture, 0) &&
        pci::config_read(fixture, 4, 2, after) == pci::ConfigResult::Ok && command == after;
    // No IRQ programming attempt even in the test. Confirm no enabled or
    // newly-routed source from this software reservation; hardware untouched.
    if (!pci::release_reservation(fixture, &owner, RP::Preattach, token) || !valid ||
        pci::reservation_purpose(fixture) != RP::None ||
        pci::reservation_current(fixture, &owner, RP::Preattach, token)) return 0;
    term::write("[nvidia] headless PCI fixture preattach reservation checked/released; DMA and IRQ ungranted\n");
    return 1;
}

extern "C" int neko_nv_pci_check() {
    using R = pci::ConfigResult;
    // A QEMU run exercises real HAL access to its enumerated devices, with
    // NVIDIA-only handle rejection for unrelated devices. GPU handle success
    // is additionally checked on actual supported devices when present.
    if (!pci::count()) return 0;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        uint32_t limit = pci::config_size(i);
        uint32_t value;
        auto read = [&](uint32_t off, uint32_t width, uint32_t want) {
            return pci::config_read(i, off, width, value) == R::Ok && value == want;
        };
        uint32_t id = (uint32_t(d->device_id) << 16) | d->vendor_id;
        if ((limit != 256 && limit != 4096) ||
            !read(0, 4, id) || !read(0, 2, d->vendor_id) || !read(2, 2, d->device_id) ||
            !read(0, 1, d->vendor_id & 0xFF) || !read(1, 1, d->vendor_id >> 8) ||
            pci::config_read(i, limit - 4, 4, value) != R::Ok ||
            pci::config_read(i, limit - 1, 1, value) != R::Ok ||
            pci::config_read(i, 1, 2, value) != R::InvalidArgument || value != 0xFFFFFFFF ||
            pci::config_read(i, 3, 4, value) != R::InvalidArgument ||
            pci::config_read(i, 0, 3, value) != R::InvalidArgument ||
            pci::config_read(i, limit, 1, value) != R::Unsupported ||
            pci::config_read(i, 0xFFFFFFFCu, 4, value) != R::Unsupported ||
            pci::config_write(i, 1, 2, 0) != R::InvalidArgument ||
            pci::config_write(i, limit, 4, 0) != R::Unsupported ||
            !neko_nv_pci_check_abi(d->segment, d->bus, d->device, d->function,
                                    d->vendor_id, d->device_id, limit, supported(*d)))
            return 0;
        if (!supported(*d)) {
            // Even a pointer to a real unrelated PCI inventory entry must be rejected.
            void* handle = const_cast<pci::Device*>(d);
            NekoNvPciSnapshot snapshot{};
            if (neko_nv_pci_snapshot(i, &snapshot) != NEKO_NV_PCI_INVALID_DEVICE ||
                snapshot.handle || neko_nv_pci_read(handle, 0, 4, &value) != NEKO_NV_PCI_INVALID_DEVICE ||
                neko_nv_pci_write(handle, 4, 2, 0) != NEKO_NV_PCI_INVALID_DEVICE)
                return 0;
        } else {
            NekoNvIrqInfo info{};
            void* handle = neko_nv_pci_open(d->segment, d->bus, d->device, d->function, nullptr, nullptr);
            if (!handle || neko_nv_irq_inspect(handle, &info) != NEKO_NV_PCI_OK ||
                (info.flags & NEKO_NV_IRQ_ROUTED))
                return 0;
        }
    }
    NekoNvIrqInfo info{};
    uint32_t value;
    if (pci::config_read(pci::count(), 0, 4, value) != R::InvalidDevice ||
        pci::config_write(pci::count(), 0, 4, 0) != R::InvalidDevice ||
        neko_nv_irq_inspect(nullptr, &info) != NEKO_NV_PCI_INVALID_DEVICE)
        return 0;
    return 1;
}
