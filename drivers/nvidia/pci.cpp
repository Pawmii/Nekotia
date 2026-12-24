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
            if (neko_nv_pci_read(handle, 0, 4, &value) != NEKO_NV_PCI_INVALID_DEVICE ||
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
