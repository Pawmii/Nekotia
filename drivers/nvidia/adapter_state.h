#pragma once
#include <stdint.h>
#include "adapter_lifetime.h"

#ifdef __cplusplus
extern "C" {
#endif

// Persistent software-only preattach state; not a GPU claim or initialized RM.
struct NekoNvAdapterState;
struct NekoNvAdapterState *neko_nv_adapter_create(uint32_t pci_index, uint32_t boot42);
// One probe pass only. Caller checks its actual state list and seals before
// publication. Failed unpublished module load alone may retire all owners;
// normal published unload stays busy; no hotplug or GPU owner is granted.
int neko_nv_adapter_seal(uint32_t expected_live);
int neko_nv_adapter_unpublished_retire_all(void);
int neko_nv_adapter_boot_clean(void);
int neko_nv_adapter_state_check(const struct NekoNvAdapterState *adapter);
uint32_t neko_nv_adapter_reservation_status(const struct NekoNvAdapterState *adapter);
// Pure synthetic descriptor conversion test. Does not open a PCI handle,
// attach DMA, publish a GPU or call any RM device initialization.
int neko_nv_adapter_conversion_check(void);
#ifdef _NV_H_
// No unheld native pointer accessor. Raw vendor lookups take an exact ticket
// through adapter_lifetime.h, then borrow a view only during that ownership.
int neko_nv_adapter_soc_irq_idle(const nv_state_t *native);
#endif

#ifdef __cplusplus
}
#endif
