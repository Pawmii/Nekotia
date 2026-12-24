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
nv_state_t *neko_nv_adapter_native(struct NekoNvAdapterState *adapter);
#endif

#ifdef __cplusplus
}
#endif
