#pragma once
#include <stdint.h>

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
// C-only native adapter helpers. The state must come from a real identified
// PCI function. NV_OK here means a pending request record was allocated and
// initialized, NOT hardware ownership or a successful DMA domain setup.
NV_STATUS neko_nv_dma_attach_pending(nv_state_t *nv, NvU32 chip_id);
void neko_nv_dma_detach_pending(nv_state_t *nv);
// Requested bit width and hardware/width intersection ceiling; no operating
// DMA aperture can be queried until the native domain service exists.
int neko_nv_dma_pending_request(const nv_state_t *nv, uint32_t *bits, uint64_t *ceiling);
#endif

#ifdef __cplusplus
}
#endif
