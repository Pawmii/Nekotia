// PCI interrupt discovery without routing. With no live RM ISR or MSI
// teardown/quiesce facility, allocating a vector would leak it and routing it
// could invoke freed or uninitialized RM state. Hardware-advertised enable
// bits are distinct from an IRQ route actually owned by this driver.
#include "irq.h"

extern "C" NekoNvPciResult neko_nv_irq_inspect(void* handle, NekoNvIrqInfo* out) {
    if (!out) return NEKO_NV_PCI_INVALID_ARGUMENT;
    *out = {};
    uint32_t value;
    NekoNvIrqInfo info{};
    auto r = neko_nv_pci_read(handle, 0x3C, 2, &value);
    if (r != NEKO_NV_PCI_OK) return r;
    info.line = uint8_t(value);
    info.pin = uint8_t(value >> 8);
    if (info.pin >= 1 && info.pin <= 4) info.flags |= NEKO_NV_IRQ_INTX;
    else if (info.pin != 0) return NEKO_NV_PCI_IO;
    r = neko_nv_pci_read(handle, 0x06, 2, &value);
    if (r != NEKO_NV_PCI_OK) return r;
    if (value & 0x10) {
        r = neko_nv_pci_read(handle, 0x34, 1, &value);
        if (r != NEKO_NV_PCI_OK) return r;
        uint32_t at = value;
        uint64_t seen = 0;
        while (at) {
            // Conventional capability headers occupy aligned offsets 0x40..0xFC.
            if (at < 0x40 || at > 0xFC || (at & 3)) return NEKO_NV_PCI_IO;
            uint64_t mask = 1ull << (at / 4);
            if (seen & mask) return NEKO_NV_PCI_IO;
            seen |= mask;
            r = neko_nv_pci_read(handle, at, 4, &value);
            if (r != NEKO_NV_PCI_OK) return r;
            uint32_t id = value & 0xFF;
            uint32_t control = value >> 16;
            if (id == 0x05) {
                if (info.flags & NEKO_NV_IRQ_MSI) return NEKO_NV_PCI_IO;
                uint32_t msi_len = (control & 0x80) ? 14 : 10;
                if (control & 0x100) msi_len += 10; // reserved/alignment + mask + pending
                uint32_t mmc = (control >> 1) & 7;
                if (msi_len > 256 - at || mmc > 5) return NEKO_NV_PCI_IO;
                info.flags |= NEKO_NV_IRQ_MSI;
                if (control & 1) info.flags |= NEKO_NV_IRQ_MSI_ENABLED;
                info.msi_vectors = uint16_t(1u << mmc);
            } else if (id == 0x11) {
                if ((info.flags & NEKO_NV_IRQ_MSIX) || at > 256 - 12) return NEKO_NV_PCI_IO;
                info.flags |= NEKO_NV_IRQ_MSIX;
                if (control & 0x8000) info.flags |= NEKO_NV_IRQ_MSIX_ENABLED;
                if (control & 0x4000) info.flags |= NEKO_NV_IRQ_MSIX_MASKED;
                info.msix_vectors = uint16_t((control & 0x7FF) + 1);
            }
            at = (value >> 8) & 0xFF;
        }
    }
    *out = info;
    return NEKO_NV_PCI_OK;
}
