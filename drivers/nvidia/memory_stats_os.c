// Exact RM memory-usage and platform capability contracts for x86-64.
#include <nv.h>
#include <os-interface.h>
#include <os/nv_memory_type.h>
#include "bridge.h"
#include "pages.h"
#include "memory_stats_os.h"

#if !defined(NVCPU_X86_64)
#error Review the coherent-memory configuration provider for the target architecture
#endif

NvU64 NV_API_CALL os_get_reclaimable_memory_usage(void)
{
    // Pinned 620.73.04 nv-vm.c:nv_get_reclaimable_memory_usage counts only
    // idle NVIDIA sysmem_page_pools, not PMM free/available bytes, filesystem
    // cache, VRAM, or memory awaiting the last reference. The direct-release
    // native allocator has no idle page cache. Do not invent such a pool.
    NekoNvPageUsage usage = {0};
    if (!neko_nv_page_usage(&usage))
        neko_nv_log("[nvidia] native page accounting unavailable; no idle private pool reported\n");
    return usage.unused_pool_bytes;
}

NV_STATUS NV_API_CALL nv_get_device_memory_config(nv_state_t *nv,
    NvU64 *compr_addr_sys_phys, NvU64 *addr_guest_phys, NvU64 *size_guest_phys,
    NvU64 *rsvd_phys, NvU32 *addr_width, NvS32 *node_id)
{
    // Pinned nv.c implements this coherent GPU C2C/ATS memory topology
    // query only on AARCH64. Its x86-64 behavior is NOT_SUPPORTED and the
    // optional output fields are untouched. Do not interpret a PCI BAR
    // or a host allocation as coherent/onlined framebuffer memory.
    return NV_ERR_NOT_SUPPORTED;
}

NvBool NV_API_CALL nv_dma_is_map_resource_usable(nv_dma_device_t *dma_dev)
{
    // Pinned subdevice_ctrl_os_unix.c asks whether a PCIe peer BAR can
    // be DMA-remapped through an actual OS map_resource/map_phys backend.
    // Nekotia has no such backend or device-bound DMA grant. A request
    // for address width or capability inventory does not make it usable.
    // This platform-wide absence applies even to a valid native adapter;
    // no device pointer, hardware configuration or MMIO is accessed.
    return NV_FALSE;
}

static int check_live_pages(NvBool contiguous)
{
    NvU64 pte[3] = {0};
    void *owner = NULL, *map = NULL;
    void *held = NULL;
    NvU8 *cpu = NULL;
    int pin = 0, ok = 0;
    NekoNvPageUsage usage;
    if (!neko_nv_page_usage(&usage) || usage.unused_pool_bytes ||
        os_get_reclaimable_memory_usage()) return 0;
    if (nv_alloc_pages(NULL, 3, NEKO_NV_PAGE_SIZE, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, pte, &owner) != NV_OK) return 0;
    held = owner;
    const NvU64 bytes = (contiguous ? 4 : 3) * NEKO_NV_PAGE_SIZE;
    if (!neko_nv_page_usage(&usage) || usage.live_backing_bytes < bytes ||
        usage.unused_pool_bytes || os_get_reclaimable_memory_usage()) goto done;
    cpu = nv_alloc_kernel_mapping(NULL, held, 0, 0, 1, &map);
    uint64_t actual = 0;
    if (!cpu || *cpu || !pte[0] ||
        !neko_nv_mapping_cpu_frame(held, cpu, map, 0, &actual) || actual != pte[0]) goto done;
    *cpu = 0x6d;
    if (os_get_page(pte[0]) != NV_OK) goto done;
    pin = 1;
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) != NV_OK) goto done;
    owner = NULL;
    nv_free_kernel_mapping(NULL, held, cpu, map);
    map = NULL;
    // Only the physical page pin remains. Neither it nor its allocation's
    // other retained frames are idle, even though the owner was released.
    if (os_get_page_refcount(pte[0]) != 1 || !neko_nv_page_usage(&usage) ||
        usage.live_backing_bytes < bytes || usage.physically_pinned_bytes < bytes ||
        usage.unused_pool_bytes || os_get_reclaimable_memory_usage()) goto done;
    cpu = nv_alloc_kernel_mapping(NULL, held, 0, 0, 1, &map);
    if (!cpu || *cpu != 0x6d) goto done;
    void *stale = map;
    nv_free_kernel_mapping(NULL, held, cpu, map);
    map = NULL;
    if (os_put_page(pte[0]) != NV_OK) goto done;
    pin = 0;
    // Last put runs destroy_allocation/exact backing release before returning.
    // The exact lower owner checks actual scatter alias withdrawal in
    // integration before release returns; here stale allocation/map metadata
    // must no longer resolve.
    NvU32 count = 7;
    actual = 19;
    if (nv_get_num_phys_pages(held, &count) != NV_ERR_INVALID_ARGUMENT || count != 7 ||
        neko_nv_mapping_cpu_frame(held, cpu, stale, 0, &actual) || actual != 19 ||
        !neko_nv_page_usage(&usage) || usage.unused_pool_bytes ||
        os_get_reclaimable_memory_usage()) goto done;
    ok = 1;
done:
    if (map) nv_free_kernel_mapping(NULL, held, cpu, map);
    if (pin) os_put_page(pte[0]);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    return ok;
}

int neko_nv_memory_stats_check(void)
{
    NvU64 a = 11, b = 22, c = 33, d = 44;
    NvU32 width = 55;
    NvS32 node = -123;
    // Exact x86 ABI preserves all optional outputs even when unsupported.
    if (nv_get_device_memory_config(NULL, &a, &b, &c, &d, &width, &node) != NV_ERR_NOT_SUPPORTED ||
        a != 11 || b != 22 || c != 33 || d != 44 || width != 55 || node != -123 ||
        nv_get_device_memory_config(NULL, NULL, NULL, NULL, NULL, NULL, NULL) != NV_ERR_NOT_SUPPORTED ||
        nv_dma_is_map_resource_usable(NULL) != NV_FALSE ||
        !check_live_pages(NV_TRUE) || !check_live_pages(NV_FALSE))
        return 0;
    neko_nv_log("[nvidia] native NVIDIA idle page pool empty; live/pinned memory excluded; coherent GPU and peer BAR DMA unavailable\n");
    return 1;
}
