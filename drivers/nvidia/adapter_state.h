#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Persistent software-only preattach state; not a GPU claim or initialized RM.
struct NekoNvAdapterState;
struct NekoNvAdapterState *neko_nv_adapter_create(uint32_t pci_index, uint32_t boot42);
void neko_nv_adapter_destroy(struct NekoNvAdapterState *adapter);
int neko_nv_adapter_state_check(const struct NekoNvAdapterState *adapter);
uint32_t neko_nv_adapter_reservation_status(const struct NekoNvAdapterState *adapter);
// Pure synthetic descriptor conversion test. Does not open a PCI handle,
// attach DMA, publish a GPU or call any RM device initialization.
int neko_nv_adapter_conversion_check(void);
#ifdef _NV_H_
#include "pci.h"
nv_state_t *neko_nv_adapter_native(struct NekoNvAdapterState *adapter);
// Match an exact registered native state before dereferencing the supplied
// pointer, then revalidate its still-live preattach PCI identity. No claim,
// map, reset, IRQ or DMA authority. Current serialized module lifetime only.
enum NekoNvPciResult neko_nv_adapter_pci_provenance(const nv_state_t *native, void **handle);
// Read the actual native idle sentinel/count only for a registered PCI state.
// No SoC IRQ is routed by this x86 native port; no PCI/MSI result is inferred.
int neko_nv_adapter_soc_irq_idle(const nv_state_t *native);
#endif

#ifdef __cplusplus
}
#endif
