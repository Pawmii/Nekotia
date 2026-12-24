#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum NekoNvPciResult {
    NEKO_NV_PCI_OK,
    NEKO_NV_PCI_INVALID_DEVICE,
    NEKO_NV_PCI_INVALID_ARGUMENT,
    NEKO_NV_PCI_UNSUPPORTED,
    NEKO_NV_PCI_GONE,
    NEKO_NV_PCI_IO,
    NEKO_NV_PCI_NOT_READY
};

// Handles are borrowed exclusively from the immutable boot PCI inventory.
// No pointer from userspace, unenumerated BDF or unsupported device is accepted.
void *neko_nv_pci_open(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                        uint16_t *vendor, uint16_t *device);
enum NekoNvPciResult neko_nv_pci_read(void *handle, uint32_t offset, uint32_t width, uint32_t *value);
enum NekoNvPciResult neko_nv_pci_write(void *handle, uint32_t offset, uint32_t width, uint32_t value);

// Fixed-width read-only software snapshot of one enumerated GPU function.
// BAR entries follow actual PCI slots in ascending order; the high half of a
// 64-bit BAR is never an independent aperture. The handle is borrowed, not claimed.
enum NekoNvPciBarFlags {
    NEKO_NV_PCI_BAR_64 = 2,
    NEKO_NV_PCI_BAR_PREFETCH = 4
};
struct NekoNvPciBarSnapshot {
    uint64_t address, size;
    uint32_t slot, flags;
};
struct NekoNvPciSnapshot {
    uint32_t index, domain;
    uint16_t vendor, device, subsystem_vendor, subsystem_device;
    uint8_t bus, slot, function, class_code, subclass, prog_if, revision, irq_line, irq_pin;
    uint32_t config[16]; // diagnostic provenance only; NOT a saved restore image
    struct NekoNvPciBarSnapshot bars[3]; // actual first three assigned memory apertures
    void *handle;
};
enum NekoNvPciResult neko_nv_pci_snapshot(uint32_t index, struct NekoNvPciSnapshot *out);

// Signed module diagnostic; all checks are non-mutating (including on real hardware).
int neko_nv_pci_check(void);
int neko_nv_pci_check_abi(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                            uint16_t vendor, uint16_t device, uint32_t config_size, int supported);

#ifdef __cplusplus
}
#endif
