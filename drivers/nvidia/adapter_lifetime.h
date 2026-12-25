#pragma once
#include <stdint.h>
#include "pci.h"
#ifdef __cplusplus
extern "C" {
#endif

// Software-only preattach lifetime. No PCI/MMIO/DMA/IRQ or user authority.
// Each successful acquire has its own nonreused token; a copied/stale token
// cannot release another reference. The holder must not concurrently release
// its own live token while using its borrowed view. Failed outputs unchanged.
typedef struct { uint64_t token, generation; } NekoNvAdapterRef;
typedef struct {
    void *owner, *native, *pending;
    uint32_t index;
} NekoNvAdapterView;
int neko_nv_adapter_hold_state(const void *owner, NekoNvAdapterRef *out);
int neko_nv_adapter_hold_native(const void *native, NekoNvAdapterRef *out);
int neko_nv_adapter_hold_dma(const void *pending, NekoNvAdapterRef *out);
int neko_nv_adapter_ref_view(const NekoNvAdapterRef *ref, NekoNvAdapterView *out);
int neko_nv_adapter_ref_current(const NekoNvAdapterRef *ref);
int neko_nv_adapter_ref_release(NekoNvAdapterRef *ref);
enum NekoNvPciResult neko_nv_adapter_ref_pci(const NekoNvAdapterRef *ref, void **handle);
int neko_nv_adapter_ref_state_check(const NekoNvAdapterRef *ref);
int neko_nv_adapter_ref_soc_irq_idle(const NekoNvAdapterRef *ref);

// Private constructor/terminal retirement tickets, never vendor ABI or a
// device grant. Only the real boot probe may issue construction tickets;
// pending preparation uses an exact Constructing record, not a Live lookup.
typedef struct { uint64_t generation; } NekoNvAdapterBuild;
typedef struct { uint64_t generation; } NekoNvAdapterClose;
typedef struct { uint64_t generation; } NekoNvAdapterReclaim;
int neko_nv_adapter_lifetime_begin(uint32_t index, void *owner, void *native, NekoNvAdapterBuild *out);
int neko_nv_adapter_construct_view(const NekoNvAdapterBuild *build, NekoNvAdapterView *out);
int neko_nv_adapter_bind_pending(const NekoNvAdapterBuild *build, void *pending);
int neko_nv_adapter_lifetime_publish(NekoNvAdapterBuild *build);
// The constructor has completed all actual private rollback; never-published
// storage can be reclaimed. Published records cannot use this path.
int neko_nv_adapter_lifetime_abort(NekoNvAdapterBuild *build, NekoNvAdapterReclaim *reclaim, NekoNvAdapterView *out);
int neko_nv_adapter_lifetime_finish_reclaim(NekoNvAdapterReclaim *reclaim);
int neko_nv_adapter_lifetime_seal(uint32_t expected_live);
// Terminal close denies all future holds/creation even when busy. No waits
// under the registry lock. Callers retain all backing on any refusal.
int neko_nv_adapter_lifetime_close_all(void);
// 1 = exact Detaching/Reclaiming receipt, 0 = none, -1 = inconsistent or busy.
int neko_nv_adapter_lifetime_next_close(NekoNvAdapterClose *close, NekoNvAdapterView *out);
int neko_nv_adapter_close_view(const NekoNvAdapterClose *close, NekoNvAdapterView *out);
int neko_nv_adapter_lifetime_closed(NekoNvAdapterClose *close);
int neko_nv_adapter_lifetime_next_reclaim(NekoNvAdapterReclaim *reclaim, NekoNvAdapterView *out);
int neko_nv_adapter_lifetime_cold(void);
// Uncertain actual ownership must not become a failed-load unmap or reuse.
void neko_nv_adapter_lifetime_fault(void) __attribute__((noreturn));
// Private prepublication real software-lifetime fixture; no GPU/native dev.
int neko_nv_adapter_lifetime_check(void);

#ifdef __cplusplus
}
#endif
