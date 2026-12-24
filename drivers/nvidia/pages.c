// RM system memory for the x86-64 coherent, identity-mapped DMA case.
// No device is put in this mode until the platform can confirm the DMA domain.
#include <nv.h>
#include <os-interface.h>
#include <os/nv_memory_type.h>
#include "pages.h"

NvU64 os_page_size = NEKO_NV_PAGE_SIZE;
NvU64 os_max_page_size = NEKO_NV_PAGE_SIZE;
NvU64 os_page_mask = ~(NvU64)(NEKO_NV_PAGE_SIZE - 1);
NvU8 os_page_shift = 12;

struct nv_dma_device {
    NvBool direct;
    NvU64 first, last; // inclusive byte addresses
};

typedef struct {
    NvU8 *base;
    NvU32 count;
    NvBool contiguous;
    NvU32 refs; // owner plus one reference per live CPU or device mapping
} Allocation;

typedef struct {
    Allocation *allocation;
    nv_dma_device_t *device;
} DmaMapping;

// As in RM, a caller creating a mapping must already hold a reference.
static void release(Allocation *a)
{
    if (__atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        neko_nv_release_pages(a->base, a->count, a->contiguous);
        portMemFree(a);
    }
}

NV_STATUS NV_API_CALL nv_alloc_pages(nv_state_t *nv, NvU32 count, NvU64 pageSize,
    NvBool contiguous, NvU32 cache, NvBool zeroed, NvBool unencrypted, NvS32 node,
    NvU64 *pte, void **handle)
{
    if (!count || !pte || !handle) return NV_ERR_INVALID_ARGUMENT;
    *handle = NULL;
    if (pageSize != os_page_size || cache != NV_MEMORY_CACHED || node != -1 || unencrypted)
        return NV_ERR_NOT_SUPPORTED;
    // Neither branch exposes previous frame contents, even when zeroed is false.
    Allocation *a = portMemAllocNonPaged(sizeof(*a));
    if (!a) return NV_ERR_NO_MEMORY;
    a->base = neko_nv_pages(count, contiguous);
    if (!a->base) {
        portMemFree(a);
        return NV_ERR_NO_MEMORY;
    }
    a->count = count;
    a->contiguous = contiguous;
    a->refs = 1;
    for (NvU32 i = 0; i < (contiguous ? 1 : count); ++i)
        pte[i] = neko_nv_physical(a->base, i, contiguous);
    *handle = a;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_free_pages(nv_state_t *nv, NvU32 count, NvBool contiguous,
                                    NvU32 cache, void *handle)
{
    Allocation *a = handle;
    if (!a || a->count != count || a->contiguous != contiguous || cache != NV_MEMORY_CACHED)
        return NV_ERR_INVALID_ARGUMENT;
    release(a);
    return NV_OK;
}

void *NV_API_CALL nv_alloc_kernel_mapping(nv_state_t *nv, void *handle, NvU64 index,
                                         NvU32 offset, NvU64 size, void **mapping)
{
    Allocation *a = handle;
    if (!a || !mapping || index >= a->count || offset >= os_page_size || !size ||
        size > (a->count - index) * os_page_size - offset)
        return NULL;
    __atomic_add_fetch(&a->refs, 1, __ATOMIC_RELAXED);
    *mapping = a;
    return a->base + index * os_page_size + offset;
}

void NV_API_CALL nv_free_kernel_mapping(nv_state_t *nv, void *handle, void *address, void *mapping)
{
    if (mapping && mapping == handle) release(mapping);
}

NV_STATUS NV_API_CALL nv_dma_map_alloc(nv_dma_device_t *dev, NvU64 count, NvU64 *addresses,
                                        NvBool contiguous, NvBool readOnly, void **handle)
{
    Allocation *a = handle ? *handle : NULL;
    if (!a || !addresses || count != a->count || contiguous != a->contiguous)
        return NV_ERR_INVALID_ARGUMENT;
    if (!dev || !dev->direct || readOnly) return NV_ERR_NOT_SUPPORTED;
    NvU32 entries = contiguous ? 1 : a->count;
    NvU64 bytes = contiguous ? count * os_page_size : os_page_size;
    // Validate the entire list before overwriting the caller's handle or array.
    for (NvU32 i = 0; i < entries; ++i) {
        NvU64 addr = neko_nv_physical(a->base, i, contiguous);
        if (addr < dev->first || addr > dev->last || bytes - 1 > dev->last - addr)
            return NV_ERR_INVALID_ADDRESS;
    }
    DmaMapping *map = portMemAllocNonPaged(sizeof(*map));
    if (!map) return NV_ERR_NO_MEMORY;
    map->allocation = a;
    map->device = dev;
    __atomic_add_fetch(&a->refs, 1, __ATOMIC_RELAXED);
    for (NvU32 i = 0; i < entries; ++i)
        addresses[i] = neko_nv_physical(a->base, i, contiguous);
    *handle = map;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_dma_unmap_alloc(nv_dma_device_t *dev, NvU64 count,
                                          NvU64 *addresses, void **handle)
{
    DmaMapping *map = handle ? *handle : NULL;
    if (!map || dev != map->device || count != map->allocation->count)
        return NV_ERR_INVALID_ARGUMENT;
    *handle = NULL;
    release(map->allocation);
    portMemFree(map);
    return NV_OK;
}

// Exercise the RM entry points on real kernel frames, without binding a PCI device.
static int check_pages(NvBool contiguous)
{
    nv_dma_device_t domain = { NV_TRUE, 0, ~(NvU64)0 };
    NvU64 pte[3] = {0, 1, 2}, addresses[3] = {1, 2, 3};
    void *owner = NULL, *cpu = NULL, *dma = NULL;
    int ok = 0;
    if (nv_alloc_pages(NULL, 3, os_page_size, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, pte, &owner) != NV_OK) return 0;
    void *held = owner;
    NvU8 *p = nv_alloc_kernel_mapping(NULL, owner, 0, os_page_size - 1, 2, &cpu);
    if (!p || p[0] || p[1]) goto done;
    p[0] = 0x5a;
    p[1] = 0xa5;
    void *bad = NULL;
    if (nv_alloc_kernel_mapping(NULL, owner, 2, 1, os_page_size, &bad) ||
        nv_alloc_kernel_mapping(NULL, owner, 0, 0, ~(NvU64)0, &bad)) goto done;
    void *candidate = owner;
    domain.last = pte[0] + os_page_size - 2;
    if (nv_dma_map_alloc(&domain, 3, addresses, contiguous, NV_FALSE, &candidate) !=
        NV_ERR_INVALID_ADDRESS || candidate != owner || addresses[0] != 1) goto done;
    domain.last = ~(NvU64)0;
    if (nv_dma_map_alloc(&domain, 3, addresses, contiguous, NV_TRUE, &candidate) !=
        NV_ERR_NOT_SUPPORTED) goto done;
    if (nv_dma_map_alloc(&domain, 3, addresses, contiguous, NV_FALSE, &candidate) != NV_OK)
        goto done;
    dma = candidate;
    for (NvU32 i = 0; i < (contiguous ? 1 : 3); ++i)
        if (addresses[i] != pte[i] || (pte[i] & ~os_page_mask)) goto done;
    if (contiguous && (pte[1] != 1 || addresses[1] != 2)) goto done;
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) != NV_OK) goto done;
    owner = NULL;
    if (nv_dma_unmap_alloc(&domain, 2, addresses, &dma) != NV_ERR_INVALID_ARGUMENT) goto done;
    if (nv_dma_unmap_alloc(&domain, 3, addresses, &dma) != NV_OK) goto done;
    ok = !dma && p[0] == 0x5a && p[1] == 0xa5;
done:
    if (dma) nv_dma_unmap_alloc(&domain, 3, addresses, &dma);
    if (cpu) nv_free_kernel_mapping(NULL, held, p, cpu);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    return ok;
}

int neko_nv_pages_check(void)
{
    return check_pages(NV_TRUE) && check_pages(NV_FALSE);
}
