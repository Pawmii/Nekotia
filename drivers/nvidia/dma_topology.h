#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
// Firmware-only report for a genuine enumerated adapter. Numeric values mirror
// runtime dma_topology enums; no active domain, translation, or DMA permission.
struct NekoNvDmaTopologyReport {
    uint32_t source, firmware_state, match, scope;
    uint32_t host_address_bits, unit_count, matching_units;
    uint16_t segment, requester;
    uint8_t incomplete, reserved_constraints, constraints_unknown;
};
int neko_nv_dma_topology_for_adapter(uint32_t index, const void *borrowed_handle,
                                     struct NekoNvDmaTopologyReport *out);
int neko_nv_dma_topology_check(int profile);

#ifdef __cplusplus
}
#endif
