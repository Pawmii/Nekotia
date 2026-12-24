#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Before RM owns a device, only bounded read-only UC probe mappings are allowed.
// Exact pointer and original byte length are required for teardown.
const void *neko_nv_mmio_probe_map(uint64_t phys, uint64_t size);
int neko_nv_mmio_probe_unmap(const void *ptr, uint64_t size);
int neko_nv_mmio_check(int require_fixture);
int neko_nv_mmio_check_abi(uint64_t phys, const void *probe, uint64_t size);

#ifdef __cplusplus
}
#endif
