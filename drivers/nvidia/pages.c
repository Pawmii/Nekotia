// RM system memory and DMA requirements. CPU-physical frames aren't GPU
// bus addresses. No live device mapping until the platform grants ownership
// and a proven DMA domain; the host-only range/pin exercise below is separate.
#include <nv.h>
#include <os-interface.h>
#include <os/nv_memory_type.h>
#include "pages.h"
#include "dma_domain.h"
#include "bridge.h"
#include "published/turing/tu102/hwproject.h"

NvU64 os_page_size = NEKO_NV_PAGE_SIZE;
NvU64 os_max_page_size = NEKO_NV_PAGE_SIZE;
NvU64 os_page_mask = ~(NvU64)(NEKO_NV_PAGE_SIZE - 1);
NvU8 os_page_shift = 12;

// GA106 uses GpuArch's TU102 system-physical-width HAL (47 bits). Its
// gpuarchGetDmaAddrWidth default HAL returns zero; osinit.c uses the fallback.
// This is NOT an effective bus address mask.
#define GA106_DMA_BITS NV_CHIP_EXTENDED_SYSTEM_PHYSICAL_ADDRESS_BITS
_Static_assert(GA106_DMA_BITS == 47, "review GA106's pinned architecture fallback");

typedef struct {
    NvU64 first, last; // inclusive byte addresses
} DmaRange;

typedef struct {
    NvU32 architectureBits, requestedBits;
    NvU64 requestedLimit, ceiling;
    NvBool valid;
} DmaConstraint;

static int width_mask(NvU32 bits, NvU64 *out)
{
    if (!bits || bits > 64 || !out) return 0;
    *out = bits == 64 ? ~(NvU64)0 : ((NvU64)1 << bits) - 1;
    return 1;
}

// Intersect the hardware requirement with the RM-requested width. A platform
// aperture is a separate prerequisite and must never be inferred from either.
static int set_request(DmaConstraint *c, NvU32 architectureBits, NvU32 bits)
{
    NvU64 hardware = 0, requested = 0;
    c->architectureBits = architectureBits;
    c->requestedBits = bits;
    c->requestedLimit = c->ceiling = 0;
    c->valid = NV_FALSE;
    if (!width_mask(architectureBits, &hardware) || !width_mask(bits, &requested))
        return 0;
    c->requestedLimit = requested;
    c->ceiling = hardware < requested ? hardware : requested;
    c->valid = NV_TRUE;
    return 1;
}

static int intersect_aperture(const DmaConstraint *c, DmaRange aperture, DmaRange *out)
{
    if (!c->valid || !out || aperture.first > aperture.last ||
        aperture.first > c->ceiling)
        return 0;
    out->first = aperture.first;
    out->last = aperture.last < c->ceiling ? aperture.last : c->ceiling;
    return 1;
}

static int range_contains(DmaRange range, NvU64 addr, NvU64 bytes)
{
    return bytes && addr >= range.first && addr <= range.last &&
           bytes - 1 <= range.last - addr;
}

int neko_nv_dma_report_ga106(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                             uint32_t chip_id, NekoNvDmaRequirement *out)
{
    if (!out) return 0;
    portMemSet(out, 0, sizeof(*out));
    if (domain > 0xffffu || slot >= 32 || function >= 8 || chip_id != 0x176u)
        return 0;
    NvU16 vendor = 0, device = 0;
    if (!os_pci_init_handle(domain, bus, slot, function, &vendor, &device) ||
        vendor != 0x10deu || device != 0x2504u)
        return 0;
    NvU64 mask;
    if (!width_mask(GA106_DMA_BITS, &mask)) return 0;
    *out = (NekoNvDmaRequirement){
        .domain = domain, .bus = bus, .slot = slot, .function = function,
        .vendor = vendor, .device = device, .chip_id = chip_id,
        .architecture_bits = GA106_DMA_BITS, .architecture_limit = mask,
        .state = NEKO_NV_DMA_REPORTED_ONLY
    };
    return 1;
}

// Persistent pending descriptor tied to the actual native NV adapter state.
// Its request state is independent of device ownership, a DMA grant and any
// effective OS DMA mask. It does not expose a usable address domain.
struct nv_dma_device {
    nv_state_t *native;
    NekoNvDmaRequirement requirement;
    DmaConstraint requested;
};

static int state_matches(const nv_state_t *nv, const nv_dma_device_t *dev)
{
    if (!nv || !dev || nv->dma_dev != dev || dev->native != nv || (nv->flags & NV_FLAG_CONTROL) ||
        dev->requirement.state != NEKO_NV_DMA_REPORTED_ONLY)
        return 0;
    const NekoNvDmaRequirement *r = &dev->requirement;
    return r->domain == nv->pci_info.domain && r->bus == nv->pci_info.bus &&
           r->slot == nv->pci_info.slot && r->function == nv->pci_info.function &&
           r->vendor == nv->pci_info.vendor_id && r->device == nv->pci_info.device_id;
}

void NV_API_CALL nv_set_dma_address_size(nv_state_t *nv, NvU32 bits)
{
    if (!nv || !state_matches(nv, nv->dma_dev)) {
        neko_nv_log("[nvidia] RM DMA width request without a native adapter state\n");
        return;
    }
    nv_dma_device_t *dev = nv->dma_dev;
    // As upstream osDmaSetAddressSize documents, initialization is serialized;
    // no live mappings can be held before this domain service is implemented.
    // Never report a usable OS mask and don't write a hardware configuration.
    nv->dma_mask = 0;
    if (!set_request(&dev->requested, dev->requirement.architecture_bits, bits))
        neko_nv_log("[nvidia] invalid RM DMA width request\n");
    else
        neko_nv_log("[nvidia] RM DMA width recorded; platform domain unavailable\n");
}

NV_STATUS neko_nv_dma_attach_pending(nv_state_t *nv, NvU32 chip_id)
{
    if (!nv || (nv->flags & NV_FLAG_CONTROL) || nv->dma_dev || nv->niso_dma_dev)
        return NV_ERR_INVALID_STATE;
    NekoNvDmaRequirement requirement;
    if (!neko_nv_dma_report_ga106(nv->pci_info.domain, nv->pci_info.bus,
                                  nv->pci_info.slot, nv->pci_info.function,
                                  chip_id, &requirement) ||
        requirement.vendor != nv->pci_info.vendor_id ||
        requirement.device != nv->pci_info.device_id)
        return NV_ERR_INVALID_DEVICE;
    nv_dma_device_t *dev = portMemAllocNonPaged(sizeof(*dev));
    if (!dev) return NV_ERR_NO_MEMORY;
    portMemSet(dev, 0, sizeof(*dev));
    dev->native = nv;
    dev->requirement = requirement;
    nv->dma_dev = dev;
    // Mirror osinit.c's architecture-width request, but only record it. The
    // actual upstream initialization cannot progress to its consumers until
    // the kernel grants device ownership, aperture, and DMA mappings.
    nv_set_dma_address_size(nv, requirement.architecture_bits);
    if (!dev->requested.valid) {
        neko_nv_dma_detach_pending(nv);
        return NV_ERR_INVALID_STATE;
    }
    return NV_OK;
}

void neko_nv_dma_detach_pending(nv_state_t *nv)
{
    if (!nv || !nv->dma_dev || nv->dma_dev->native != nv) return;
    nv_dma_device_t *dev = nv->dma_dev;
    nv->dma_dev = NULL;
    nv->dma_mask = 0;
    portMemFree(dev);
}

int neko_nv_dma_pending_request(const nv_state_t *nv, uint32_t *bits, uint64_t *ceiling)
{
    if (!nv || !bits || !ceiling || !state_matches(nv, nv->dma_dev) ||
        !nv->dma_dev->requested.valid || nv->dma_mask)
        return 0;
    *bits = nv->dma_dev->requested.requestedBits;
    *ceiling = nv->dma_dev->requested.ceiling;
    return 1;
}

typedef struct {
    NvU8 *base;
    NvU32 count;
    NvBool contiguous;
    NvU64 refs; // RM owner, explicit references, CPU and device mappings
    NekoNvHostFrame frames[]; // one per actual OS page, even for contiguous allocations
} Allocation;

// Distinct temporary host-only domain for the signed self-test. It validates
// actual CPU frames and exercises pins, but is not an nv_dma_device_t and
// cannot be supplied to the real RM mapping API.
typedef struct {
    DmaConstraint constraint;
    DmaRange aperture;
} HostRangeTest;

typedef struct {
    Allocation *allocation;
    const HostRangeTest *test;
} HostRangePin;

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
    if (readOnly) return NV_ERR_NOT_SUPPORTED;
    // A valid requested width or a PCI probe is not a DMA grant. No DMAR/
    // IVRS/IOMMU domain service or device ownership exists yet, so no mapping
    // may overwrite the caller's page array or the original allocation handle.
    if (dev && dev->native && (!state_matches(dev->native, dev) || !dev->requested.valid))
        return NV_ERR_INVALID_STATE;
    return NV_ERR_NOT_READY;
}

NV_STATUS NV_API_CALL nv_dma_unmap_alloc(nv_dma_device_t *dev, NvU64 count,
                                          NvU64 *addresses, void **handle)
{
    if (!handle || !*handle || !addresses || !count) return NV_ERR_INVALID_ARGUMENT;
    // No device-bound mapping can be created without a platform DMA grant.
    return NV_ERR_NOT_READY;
}

// Exercise the shared width/intersection/range rules with physical host RAM
// and the actual allocation refcounts, using only a test-local aperture.
static NV_STATUS host_range_pin(const HostRangeTest *test, NvU64 count, NvU64 *addresses,
                               NvBool contiguous, NvBool readOnly, void **handle)
{
    Allocation *a = handle ? *handle : NULL;
    if (!a || !addresses || count != a->count || contiguous != a->contiguous)
        return NV_ERR_INVALID_ARGUMENT;
    if (readOnly) return NV_ERR_NOT_SUPPORTED;
    DmaRange range;
    if (!test || !intersect_aperture(&test->constraint, test->aperture, &range))
        return NV_ERR_INVALID_ADDRESS;
    NvU32 entries = contiguous ? 1 : a->count;
    NvU64 bytes = contiguous ? count * os_page_size : os_page_size;
    // Validate the entire list before changing anything.
    for (NvU32 i = 0; i < entries; ++i)
        if (!range_contains(range, a->frames[i].physical, bytes))
            return NV_ERR_INVALID_ADDRESS;
    HostRangePin *pin = portMemAllocNonPaged(sizeof(*pin));
    if (!pin) return NV_ERR_NO_MEMORY;
    pin->allocation = a;
    pin->test = test;
    retain(a);
    for (NvU32 i = 0; i < entries; ++i)
        addresses[i] = a->frames[i].physical;
    *handle = pin;
    return NV_OK;
}

static NV_STATUS host_range_unpin(const HostRangeTest *test, NvU64 count, void **handle)
{
    HostRangePin *pin = handle ? *handle : NULL;
    if (!pin || test != pin->test || count != pin->allocation->count)
        return NV_ERR_INVALID_ARGUMENT;
    *handle = NULL;
    release(pin->allocation);
    portMemFree(pin);
    return NV_OK;
}

static int check_constraints(void)
{
    DmaConstraint c;
    DmaRange r;
    NekoNvDmaRequirement report;
    uint32_t pendingBits = 123;
    uint64_t pendingCeiling = 456;
    if (neko_nv_dma_attach_pending(NULL, 0x176u) != NV_ERR_INVALID_STATE ||
        neko_nv_dma_pending_request(NULL, &pendingBits, &pendingCeiling) ||
        pendingBits != 123 || pendingCeiling != 456)
        return 0;
    neko_nv_dma_detach_pending(NULL);
    // Invalid BDF and invalid chip checks use actual report validation, not
    // a dummy adapter masquerading as an identified GPU.
    if (neko_nv_dma_report_ga106(0x10000u, 0, 0, 0, 0x176u, &report) ||
        report.state != NEKO_NV_DMA_NO_REQUIREMENT ||
        neko_nv_dma_report_ga106(0, 0, 32, 0, 0x176u, &report) ||
        neko_nv_dma_report_ga106(0, 0, 0, 8, 0x176u, &report) ||
        neko_nv_dma_report_ga106(0, 0, 0, 0, 0, &report))
        return 0;
    // Real GA106 ceiling, valid narrower and full-width requests, no shift
    // by 64, no success for invalid width or a disjoint platform aperture.
    if (!set_request(&c, GA106_DMA_BITS, GA106_DMA_BITS) ||
        c.ceiling != (((NvU64)1 << GA106_DMA_BITS) - 1) ||
        !set_request(&c, GA106_DMA_BITS, 64) ||
        c.requestedLimit != ~(NvU64)0 ||
        c.ceiling != (((NvU64)1 << GA106_DMA_BITS) - 1) ||
        !intersect_aperture(&c, (DmaRange){0, ~(NvU64)0}, &r) ||
        r.first != 0 || r.last != c.ceiling ||
        !set_request(&c, GA106_DMA_BITS, 32) ||
        !intersect_aperture(&c, (DmaRange){0x1000, 0x1ffffffffull}, &r) ||
        r.first != 0x1000 || r.last != 0xffffffffull ||
        !range_contains(r, 0xfffff000ull, 4096) ||
        range_contains(r, 0xfffff000ull, 4097) ||
        range_contains(r, 0, 4096) || range_contains(r, 0x1000, 0) ||
        intersect_aperture(&c, (DmaRange){0x100000000ull, ~(NvU64)0}, &r) ||
        intersect_aperture(&c, (DmaRange){2, 1}, &r) ||
        set_request(&c, GA106_DMA_BITS, 0) || c.valid ||
        intersect_aperture(&c, (DmaRange){0, ~(NvU64)0}, &r) ||
        set_request(&c, GA106_DMA_BITS, 65) || c.valid ||
        set_request(&c, 0, 47) || c.valid ||
        !set_request(&c, GA106_DMA_BITS, 1) ||
        !intersect_aperture(&c, (DmaRange){0, ~(NvU64)0}, &r) ||
        range_contains(r, 0, NEKO_NV_PAGE_SIZE) ||
        !set_request(&c, 64, 64) ||
        !intersect_aperture(&c, (DmaRange){0, ~(NvU64)0}, &r) ||
        !range_contains(r, ~(NvU64)0, 1) ||
        range_contains(r, ~(NvU64)0, 2))
        return 0;
    return 1;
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
    HostRangeTest domain = { .aperture = {0, ~(NvU64)0} };
    if (!set_request(&domain.constraint, 64, 64)) return 0;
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
    // No actual RM device, and no DMA grant on a pending descriptor. The
    // real ABI must leave all inputs untouched, not hand out CPU addresses.
    nv_dma_device_t pending = {0};
    if (nv_dma_map_alloc(NULL, 3, addresses, contiguous, NV_FALSE, &candidate) !=
            NV_ERR_NOT_READY ||
        nv_dma_map_alloc(&pending, 3, addresses, contiguous, NV_FALSE, &candidate) !=
            NV_ERR_NOT_READY ||
        nv_dma_unmap_alloc(&pending, 3, addresses, &candidate) != NV_ERR_NOT_READY ||
        candidate != owner || addresses[0] != 1 || addresses[1] != 2 || addresses[2] != 3)
        goto done;
    domain.aperture.last = pte[0] + os_page_size - 2;
    if (host_range_pin(&domain, 3, addresses, contiguous, NV_FALSE, &candidate) !=
        NV_ERR_INVALID_ADDRESS || candidate != owner || addresses[0] != 1) goto done;
    domain.aperture.last = ~(NvU64)0;
    if (host_range_pin(&domain, 3, addresses, contiguous, NV_TRUE, &candidate) !=
        NV_ERR_NOT_SUPPORTED) goto done;
    if (host_range_pin(&domain, 3, addresses, contiguous, NV_FALSE, &candidate) != NV_OK)
        goto done;
    dma = candidate;
    for (NvU32 i = 0; i < (contiguous ? 1 : 3); ++i)
        if (addresses[i] != pte[i] || (pte[i] & ~os_page_mask)) goto done;
    if (contiguous && (pte[1] != 1 || addresses[1] != 2)) goto done;
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) != NV_OK) goto done;
    owner = NULL;
    if (host_range_unpin(&domain, 2, &dma) != NV_ERR_INVALID_ARGUMENT) goto done;
    if (host_range_unpin(&domain, 3, &dma) != NV_OK) goto done;
    if (dma || p[0] != 0x5a || p[1] != 0xa5) goto done;
    nv_free_kernel_mapping(NULL, held, p, cpu);
    cpu = NULL;
    // Only the explicit allocation reference remains. The borrowed descriptors
    // are still valid; enumeration itself must not leak any additional pins.
    ok = __atomic_load_n(&held->refs, __ATOMIC_ACQUIRE) == 1 &&
         check_frame_list(held, pte);
done:
    if (dma) host_range_unpin(&domain, 3, &dma);
    if (cpu) nv_free_kernel_mapping(NULL, held, p, cpu);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    nv_dec_alloc_refcount(NULL, held);
    return ok;
}

int neko_nv_pages_check(void)
{
    return check_constraints() && check_pages(NV_TRUE) && check_pages(NV_FALSE);
}
