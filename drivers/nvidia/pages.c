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
    NvU64 refs; // RM owner, explicit references, CPU and device mappings
    NekoNvHostFrame frames[]; // one per actual OS page, even for contiguous allocations
} Allocation;

typedef struct {
    Allocation *allocation;
    nv_dma_device_t *device;
} DmaMapping;

// As in RM, a caller creating a mapping must already hold a reference.
static void retain(Allocation *a)
{
    __atomic_add_fetch(&a->refs, 1, __ATOMIC_RELAXED);
}

static void release(Allocation *a)
{
    if (__atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        neko_nv_release_pages(a->base, a->count, a->contiguous);
        portMemFree(a);
    }
}

void NV_API_CALL nv_inc_alloc_refcount(void *handle)
{
    retain(handle);
}

void NV_API_CALL nv_dec_alloc_refcount(nv_state_t *nv, void *handle)
{
    release(handle);
}

NV_STATUS NV_API_CALL nv_get_num_phys_pages(void *handle, NvU32 *count)
{
    Allocation *a = handle;
    if (!a || !count) return NV_ERR_INVALID_ARGUMENT;
    *count = a->count;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_get_phys_pages(void *handle, void *pages, NvU32 *count)
{
    Allocation *a = handle;
    const NekoNvHostFrame **out = pages;
    if (!a || !out || !count) return NV_ERR_INVALID_ARGUMENT;
    NvU32 n = *count < a->count ? *count : a->count;
    for (NvU32 i = 0; i < n; ++i) out[i] = &a->frames[i];
    *count = n;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_alloc_pages(nv_state_t *nv, NvU32 count, NvU64 pageSize,
    NvBool contiguous, NvU32 cache, NvBool zeroed, NvBool unencrypted, NvS32 node,
    NvU64 *pte, void **handle)
{
    if (!handle) return NV_ERR_INVALID_ARGUMENT;
    *handle = NULL;
    if (!count || !pte) return NV_ERR_INVALID_ARGUMENT;
    if (pageSize != os_page_size || cache != NV_MEMORY_CACHED || node != -1 || unencrypted)
        return NV_ERR_NOT_SUPPORTED;
    // Neither branch exposes previous frame contents, even when zeroed is false.
    NvU8 *base = neko_nv_pages(count, contiguous);
    if (!base) return NV_ERR_NO_MEMORY;
    // count is 32-bit; the native object size and arithmetic are 64-bit.
    Allocation *a = portMemAllocNonPaged(sizeof(*a) + (NvU64)count * sizeof(a->frames[0]));
    if (!a) {
        neko_nv_release_pages(base, count, contiguous);
        return NV_ERR_NO_MEMORY;
    }
    a->base = base;
    a->count = count;
    a->contiguous = contiguous;
    a->refs = 1;
    for (NvU32 i = 0; i < count; ++i) {
        NvU64 addr = neko_nv_physical(base, i, contiguous);
        if ((addr & (NEKO_NV_PAGE_SIZE - 1)) != 0) {
            release(a);
            return NV_ERR_INVALID_ADDRESS;
        }
        a->frames[i].physical = addr;
    }
    for (NvU32 i = 0; i < (contiguous ? 1 : count); ++i)
        pte[i] = a->frames[i].physical;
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
    retain(a);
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
        NvU64 addr = a->frames[i].physical;
        if (addr < dev->first || addr > dev->last || bytes - 1 > dev->last - addr)
            return NV_ERR_INVALID_ADDRESS;
    }
    DmaMapping *map = portMemAllocNonPaged(sizeof(*map));
    if (!map) return NV_ERR_NO_MEMORY;
    map->allocation = a;
    map->device = dev;
    retain(a);
    for (NvU32 i = 0; i < entries; ++i)
        addresses[i] = a->frames[i].physical;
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

// Compare descriptor identity and contents with live kernel page translations.
// The count is in/out, and short buffers (including zero capacity) must not
// acquire references or overwrite the first unused slot.
static int check_frame_list(Allocation *a, NvU64 *pte)
{
    NekoNvHostFrame guard = {0};
    const NekoNvHostFrame *out[4] = { &guard, &guard, &guard, &guard };
    NvU32 n = 17;
    if (nv_get_num_phys_pages(NULL, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_num_phys_pages(a, NULL) != NV_ERR_INVALID_ARGUMENT ||
        nv_get_phys_pages(a, NULL, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_phys_pages(NULL, out, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_phys_pages(a, out, NULL) != NV_ERR_INVALID_ARGUMENT || out[0] != &guard)
        return 0;
    if (nv_get_num_phys_pages(a, &n) != NV_OK || n != 3) return 0;
    n = 0;
    if (nv_get_phys_pages(a, out, &n) != NV_OK || n || out[0] != &guard) return 0;
    n = 1;
    if (nv_get_phys_pages(a, out, &n) != NV_OK || n != 1 || !out[0] || out[0] == &guard ||
        out[1] != &guard) return 0;
    const NekoNvHostFrame *first = out[0];
    n = ~(NvU32)0;
    if (nv_get_phys_pages(a, out, &n) != NV_OK || n != 3 ||
        out[0] != first || out[3] != &guard) return 0;
    for (NvU32 i = 0; i < n; ++i) {
        NvU64 expected = a->contiguous ? pte[0] + i * os_page_size : pte[i];
        if (!out[i] || out[i] == &guard || out[i]->physical != expected ||
            out[i]->physical != neko_nv_physical(a->base, i, a->contiguous))
            return 0;
        for (NvU32 j = 0; j < i; ++j)
            if (out[i] == out[j] || out[i]->physical == out[j]->physical) return 0;
    }
    return 1;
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
    Allocation *held = owner;
    // Hold an explicit RM reference in addition to the allocation owner.
    nv_inc_alloc_refcount(held);
    NvU8 *p = NULL;
    if (!check_frame_list(held, pte)) goto done;
    p = nv_alloc_kernel_mapping(NULL, owner, 0, os_page_size - 1, 2, &cpu);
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
    if (dma || p[0] != 0x5a || p[1] != 0xa5) goto done;
    nv_free_kernel_mapping(NULL, held, p, cpu);
    cpu = NULL;
    // Only the explicit allocation reference remains. The borrowed descriptors
    // are still valid; enumeration itself must not leak any additional pins.
    ok = __atomic_load_n(&held->refs, __ATOMIC_ACQUIRE) == 1 &&
         check_frame_list(held, pte);
done:
    if (dma) nv_dma_unmap_alloc(&domain, 3, addresses, &dma);
    if (cpu) nv_free_kernel_mapping(NULL, held, p, cpu);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    nv_dec_alloc_refcount(NULL, held);
    return ok;
}

int neko_nv_pages_check(void)
{
    return check_pages(NV_TRUE) && check_pages(NV_FALSE);
}
