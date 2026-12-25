#pragma once
#include <stdint.h>
#include "adapter_lifetime.h"

#ifdef __cplusplus
extern "C" {
#endif

enum NekoNvDmaRequirementState {
    NEKO_NV_DMA_NO_REQUIREMENT = 0,
    NEKO_NV_DMA_REPORTED_ONLY = 1 // hardware requirement; NO device owner or DMA grant
};

// Reported architectural limit for one identified physical adapter. It
// describes the request RM will make, never the OS's effective DMA aperture.
typedef struct {
    uint32_t domain;
    uint8_t bus, slot, function;
    uint16_t vendor, device;
    uint32_t chip_id, architecture_bits;
    uint64_t architecture_limit;
    enum NekoNvDmaRequirementState state;
} NekoNvDmaRequirement;

// The caller must already have read BOOT42 through the permitted probe alias.
// Verify the BDF against the read-only PCI inventory; no claiming or mapping.
int neko_nv_dma_report_ga106(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                             uint32_t chip_id, NekoNvDmaRequirement *out);

#ifdef _NV_H_
// Private adapter constructor/retirement receipts only. Prepare binds the
// actual separate allocated pending owner to the Constructing registry
// before assigning nv->dma_dev; NV_OK is metadata, never a DMA grant.
// Detach invalidates exactly that metadata, but DOES NOT free its storage:
// actual private abort/terminal zero-ticket registry reclaim owns the free.
NV_STATUS neko_nv_dma_prepare_pending(const NekoNvAdapterBuild *build, NvU32 chip_id);
int neko_nv_dma_prepared_request(const NekoNvAdapterBuild *build, uint32_t *bits, uint64_t *ceiling);
int neko_nv_dma_detach_build(const NekoNvAdapterBuild *build);
int neko_nv_dma_detach_close(const NekoNvAdapterClose *close);
// Live request only: acquire exact native registry identity before reading
// it. Return requested width/intersection ceiling, never an operating mask.
int neko_nv_dma_pending_request(const nv_state_t *nv, uint32_t *bits, uint64_t *ceiling);
#endif

#ifdef __cplusplus
}
#endif
