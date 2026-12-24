// Upstream os_map_kernel_space has no protection argument and promises a
// writable mapping. A read-only BOOT register probe must not masquerade as it.
// Until real RM ownership exists, refuse this mapping mode explicitly.
#include <nv.h>
#include <os-interface.h>
#include <os/nv_memory_type.h>
#include "bridge.h"
#include "mmio.h"

void *NV_API_CALL os_map_kernel_space(NvU64 start, NvU64 size, NvU32 mode)
{
    (void)start;
    (void)size;
    (void)mode;
    neko_nv_log("[nvidia] RM kernel-space mapping unavailable before device ownership\n");
    return NULL;
}

void NV_API_CALL os_unmap_kernel_space(void *address, NvU64 size)
{
    (void)size;
    // No upstream writable mapping has been returned. Do not accept an
    // arbitrary address for unmapping, even if it is a live read-only probe.
    if (address)
        neko_nv_log("[nvidia] no owned RM kernel-space mapping to unmap\n");
}

int neko_nv_mmio_check_abi(uint64_t phys, const void *probe, uint64_t size)
{
    os_unmap_kernel_space((void *)probe, size);
    return !os_map_kernel_space(phys, 4096, NV_MEMORY_UNCACHED) &&
           !os_map_kernel_space(phys, 4096, NV_MEMORY_WRITECOMBINED) &&
           !os_map_kernel_space(phys, 4096, NV_MEMORY_CACHED) &&
           !os_map_kernel_space(phys, 4096, 0xFFFFFFFFu);
}
