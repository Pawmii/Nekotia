#pragma once
#include "pci.h"

#ifdef __cplusplus
extern "C" {
#endif

// Snapshot of advertised hardware interrupt capabilities, not an IRQ claim.
enum NekoNvIrqFlags {
    NEKO_NV_IRQ_INTX = 1u << 0,
    NEKO_NV_IRQ_MSI = 1u << 1,
    NEKO_NV_IRQ_MSIX = 1u << 2,
    NEKO_NV_IRQ_MSI_ENABLED = 1u << 3,
    NEKO_NV_IRQ_MSIX_ENABLED = 1u << 4,
    NEKO_NV_IRQ_MSIX_MASKED = 1u << 5,
    NEKO_NV_IRQ_ROUTED = 1u << 6
};
struct NekoNvIrqInfo {
    uint32_t flags;
    uint16_t msi_vectors, msix_vectors;
    uint8_t line, pin;
};

enum NekoNvPciResult neko_nv_irq_inspect(void *handle, struct NekoNvIrqInfo *out);

#ifdef __cplusplus
}
#endif
