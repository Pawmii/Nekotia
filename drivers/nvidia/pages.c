// RM system memory and DMA requirements. CPU-physical frames aren't GPU
// bus addresses. No live device mapping until the platform grants ownership
// and a proven DMA domain; the host-only range/pin exercise below is separate.
#include <nv.h>
#include <os-interface.h>
#include <os/nv_memory_type.h>
#include <mem_mgr/io_vaspace.h>
#include "pages.h"
#include "dma_domain.h"
#include "adapter_state.h"
#include "bridge.h"
#include "platform_os.h"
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

// Call only with an exact constructor/closing view, or a held live view.
// The pending pointer and nv_state_t are registry-proven before this helper
// dereferences either. Neither reservation nor width denotes a device owner.
static int unbound_native(const NekoNvAdapterView *view)
{
    const nv_state_t *nv = view->native;
    return view->owner && nv && nv->os_state == view->owner && nv->handle &&
           !(nv->flags & NV_FLAG_CONTROL) && !nv->niso_dma_dev && !nv->dma_mask &&
           nv->iovaspace_id == NV_IOVA_DOMAIN_NONE;
}

static int state_matches(const NekoNvAdapterView *view)
{
    if (!view->pending || !unbound_native(view)) return 0;
    const nv_state_t *nv = view->native;
    const nv_dma_device_t *dev = view->pending;
    if (nv->dma_dev != dev || dev->native != nv ||
        dev->requirement.state != NEKO_NV_DMA_REPORTED_ONLY)
        return 0;
    const NekoNvDmaRequirement *r = &dev->requirement;
    return r->domain == nv->pci_info.domain && r->bus == nv->pci_info.bus &&
           r->slot == nv->pci_info.slot && r->function == nv->pci_info.function &&
           r->vendor == 0x10deu && r->device == 0x2504u &&
           r->vendor == nv->pci_info.vendor_id && r->device == nv->pci_info.device_id &&
           r->chip_id == 0x176u && r->architecture_bits == GA106_DMA_BITS &&
           r->architecture_limit == (((NvU64)1 << GA106_DMA_BITS) - 1);
}

static void release_adapter(NekoNvAdapterRef *ref)
{
    if (!neko_nv_adapter_ref_release(ref)) neko_nv_adapter_lifetime_fault();
}

void NV_API_CALL nv_set_dma_address_size(nv_state_t *nv, NvU32 bits)
{
    NekoNvAdapterRef ref = {0};
    NekoNvAdapterView view = {0};
    // The pointer itself is only an equality key until an exact hold.
    if (!neko_nv_adapter_hold_native(nv, &ref)) {
        neko_nv_log("[nvidia] RM DMA width request without a native adapter state\n");
        return;
    }
    int matched = 0, ok = 0;
    if (neko_nv_adapter_ref_view(&ref, &view) && view.native == nv) {
        neko_nv_dma_metadata_lock();
        matched = state_matches(&view);
        if (matched) {
            nv_dma_device_t *dev = view.pending;
            // Only the requested metadata is mutable while published.
            // Do NOT overwrite even a zero operating mask; any nonzero
            // mask or assigned IOVA domain is an incompatible owner state.
            ok = set_request(&dev->requested, dev->requirement.architecture_bits, bits);
        }
        neko_nv_dma_metadata_unlock();
    }
    release_adapter(&ref);
    if (!matched) neko_nv_log("[nvidia] RM DMA width request without a native adapter state\n");
    else if (!ok) neko_nv_log("[nvidia] invalid RM DMA width request\n");
    else neko_nv_log("[nvidia] RM DMA width recorded; platform domain unavailable\n");
}

NV_STATUS neko_nv_dma_prepare_pending(const NekoNvAdapterBuild *build, NvU32 chip_id)
{
    NekoNvAdapterView view = {0};
    // Entirely private construction: no live callback acquisition or
    // public raw nv access before the actual registry binds this owner.
    if (!neko_nv_adapter_construct_view(build, &view) || view.pending || !unbound_native(&view))
        return NV_ERR_INVALID_STATE;
    nv_state_t *nv = view.native;
    if (nv->dma_dev) return NV_ERR_INVALID_STATE;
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
    // Mirror osinit.c's actual architecture-width request directly in the
    // private pending metadata. The live vendor setter is not used here.
    if (!set_request(&dev->requested, requirement.architecture_bits, requirement.architecture_bits) ||
        !neko_nv_adapter_bind_pending(build, dev)) {
        portMemFree(dev); // never bound or exposed
        return NV_ERR_INVALID_STATE;
    }
    // No fallible operation after exact registry binding. Terminal reclaim
    // now owns this separate allocation, not the pending detach helper.
    nv->dma_dev = dev;
    return NV_OK;
}

static int pending_request_held(const NekoNvAdapterView *view, uint32_t *bits, uint64_t *ceiling)
{
    int ok = 0;
    neko_nv_dma_metadata_lock();
    if (state_matches(view)) {
        const nv_dma_device_t *dev = view->pending;
        if (dev->requested.valid) {
            *bits = dev->requested.requestedBits;
            *ceiling = dev->requested.ceiling;
            ok = 1;
        }
    }
    neko_nv_dma_metadata_unlock();
    return ok;
}

int neko_nv_dma_prepared_request(const NekoNvAdapterBuild *build, uint32_t *bits, uint64_t *ceiling)
{
    NekoNvAdapterView view = {0};
    if (!bits || !ceiling || !neko_nv_adapter_construct_view(build, &view)) return 0;
    return pending_request_held(&view, bits, ceiling);
}

static int detach_metadata(const NekoNvAdapterView *view)
{
    int ok = 0;
    // Actual constructing/terminal zero-reference ticket excludes live
    // consumers. Require exact pending identity and unbound metadata; an
    // invalid requested width alone is not a reason to leak a sound owner.
    neko_nv_dma_metadata_lock();
    if (state_matches(view)) {
        nv_state_t *nv = view->native;
        nv_dma_device_t *dev = view->pending;
        nv->dma_dev = NULL;
        *dev = (nv_dma_device_t){0};
        ok = 1;
    }
    neko_nv_dma_metadata_unlock();
    // Never portMemFree here. The registry retains the actual tombstone
    // storage through every detach, then frees it exactly once at reclaim.
    return ok;
}

int neko_nv_dma_detach_build(const NekoNvAdapterBuild *build)
{
    NekoNvAdapterView view = {0};
    return neko_nv_adapter_construct_view(build, &view) && detach_metadata(&view);
}

int neko_nv_dma_detach_close(const NekoNvAdapterClose *close)
{
    NekoNvAdapterView view = {0};
    return neko_nv_adapter_close_view(close, &view) && detach_metadata(&view);
}

int neko_nv_dma_pending_request(const nv_state_t *nv, uint32_t *bits, uint64_t *ceiling)
{
    NekoNvAdapterRef ref = {0};
    NekoNvAdapterView view = {0};
    if (!bits || !ceiling || !neko_nv_adapter_hold_native(nv, &ref)) return 0;
    uint32_t requested;
    uint64_t limit;
    const int ok = neko_nv_adapter_ref_view(&ref, &view) && view.native == nv &&
                   pending_request_held(&view, &requested, &limit) &&
                   neko_nv_adapter_ref_current(&ref);
    if (ok) {
        *bits = requested;
        *ceiling = limit;
    }
    release_adapter(&ref);
    return ok;
}

typedef struct {
    NekoNvHostFrame descriptor;
    NvU32 pins; // explicit os_get_page references on this exact owned frame
} OwnedFrame;

// Native OS-private pointer-shaped identities, not addresses. The pinned
// RM stores pAllocPrivate/pPrivate opaquely and passes them back unchanged.
// Distinct noncanonical tags and nonrecycled 48-bit counters avoid ABA even
// when the private heap record or WB backing gets reused. Never dereference
// a caller's cookie; no token or PFN is exported to userspace or a device.
#define OWNER_COOKIE_TAG ((NvU64)0x9000000000000000ull)
#define MAP_COOKIE_TAG   ((NvU64)0xa000000000000000ull)
#define COOKIE_ID_MASK   (((NvU64)1 << 48) - 1)
_Static_assert(sizeof(NvUPtr) == sizeof(NvU64), "native pointer-shaped owner cookie requires x86-64 ABI");
static NvU64 next_owner_id = 1, next_map_id = 1; // allocation registry lock

static NvU64 reserve_cookie_locked(NvU64 tag, NvU64 *next)
{
    if (!*next || *next > COOKIE_ID_MASK) return 0;
    return tag | (*next)++;
}
static NvU64 cookie_value(const void *token) { return (NvU64)(NvUPtr)token; }
static void *cookie_token(NvU64 cookie) { return (void *)(NvUPtr)cookie; }
static int valid_cookie(NvU64 cookie, NvU64 tag)
{
    return (cookie & ~COOKIE_ID_MASK) == tag && (cookie & COOKIE_ID_MASK) != 0;
}

typedef struct KernelMapping {
    NvU64 cookie, byteOffset, bytes;
    NvU8 *address;
    struct KernelMapping *next;
} KernelMapping;

typedef struct Allocation {
    NvU64 cookie;
    nv_state_t *nativeOwner; // currently always NULL (actual deviceless host allocation)
    NvU8 *base; // derived from the actual native backing lease
    NekoNvBacking backing;
    NvU32 count, compoundPages;
    NvBool contiguous, quarantined;
    // Each reference protects the actual PMM block(s), not just descriptors.
    // Keep categories distinct, especially the allocation owner vs raw-page pins.
    NvU64 refs, ownerRefs, explicitRefs, kernelRefs, testRefs, inspectRefs, pagePins;
    // Each kernel reference has one real immutable per-map record. A raw
    // repeated unmap or the same returned VA must not consume another ref.
    KernelMapping *mappings;
    struct Allocation *next;
    OwnedFrame frames[];
} Allocation;

static Allocation *allocations;

static int allocation_records_idle(void)
{
    neko_nv_page_registry_lock();
    // Every record counts, including quarantined zero-reference records.
    int idle = allocations == NULL;
    neko_nv_page_registry_unlock();
    return idle;
}

int neko_nv_pages_idle(void)
{
    int allocation_idle = allocation_records_idle();
    int backing_idle = neko_nv_backing_idle();
    // Actual current private owner/dispatcher serializes operations. No
    // registry lock is held during the backing/native VMM snapshot.
    return allocation_idle && backing_idle;
}

// The pinned Linux OS query sums its cached, UNUSED NVIDIA system-memory
// page pools. Our native allocator instead sends every retired backing block
// straight to PMM. Count referenced backing separately, using actual buddy
// geometry, never as reclaimable. Even a final-reference return in progress
// is not reusable from an NVIDIA-private pool.
int neko_nv_page_usage(NekoNvPageUsage *out)
{
    if (!out) return 0;
    NekoNvPageUsage stats = {0};
    int ok = 1;
    neko_nv_page_registry_lock();
    for (Allocation *a = allocations; a; a = a->next) {
        NvU64 frames = a->contiguous ? a->compoundPages : a->count;
        NvU64 bytes = frames * NEKO_NV_PAGE_SIZE;
        if (a->quarantined || !a->refs || !frames || stats.live_backing_bytes > ~(NvU64)0 - bytes) {
            ok = 0;
            break;
        }
        stats.live_backing_bytes += bytes;
        if (a->pagePins) stats.physically_pinned_bytes += bytes;
    }
    // No cached free-list: retire_locked unpublishes, destroy_allocation
    // releases the backing to PMM. Live or pinned blocks are not a pool.
    stats.unused_pool_bytes = 0;
    neko_nv_page_registry_unlock();
    *out = ok ? stats : (NekoNvPageUsage){0};
    return ok;
}

// Distinct temporary host-only domain for the signed self-test. It validates
// actual CPU frames and exercises pins, but is not an nv_dma_device_t and
// cannot be supplied to the real RM mapping API.
typedef struct {
    DmaConstraint constraint;
    DmaRange aperture;
} HostRangeTest;

typedef struct {
    void *allocation; // exact opaque allocation identity, protected by RefTest
    NvU32 count;
    const HostRangeTest *test;
} HostRangePin;

typedef enum { RefOwner, RefExplicit, RefKernel, RefTest, RefInspect } RefKind;

static Allocation *find_handle_locked(const void *handle)
{
    const NvU64 cookie = cookie_value(handle);
    if (!valid_cookie(cookie, OWNER_COOKIE_TAG)) return NULL;
    for (Allocation *a = allocations; a; a = a->next)
        if (!a->quarantined && a->cookie == cookie) return a;
    return NULL;
}

// Only descriptors published by nv_alloc_pages participate. No PFN lookup,
// HHDM conversion or pointer dereference from an arbitrary physical address.
static Allocation *find_frame_locked(NvU64 address, NvU32 *index)
{
    if (!address || (address & (NEKO_NV_PAGE_SIZE - 1))) return NULL;
    for (Allocation *a = allocations; a; a = a->next) {
        if (a->quarantined) continue;
        if (a->contiguous) {
            NvU64 first = a->frames[0].descriptor.physical;
            if (address >= first && (address - first) / NEKO_NV_PAGE_SIZE < a->count) {
                *index = (NvU32)((address - first) / NEKO_NV_PAGE_SIZE);
                return a;
            }
        } else {
            for (NvU32 i = 0; i < a->count; ++i)
                if (a->frames[i].descriptor.physical == address) {
                    *index = i;
                    return a;
                }
        }
    }
    return NULL;
}

static NvU64 *ref_count(Allocation *a, RefKind kind)
{
    switch (kind) {
        case RefOwner: return &a->ownerRefs;
        case RefExplicit: return &a->explicitRefs;
        case RefKernel: return &a->kernelRefs;
        case RefTest: return &a->testRefs;
        case RefInspect: return &a->inspectRefs;
    }
    return NULL;
}

static int retain_locked(Allocation *a, RefKind kind)
{
    NvU64 *n = a ? ref_count(a, kind) : NULL;
    if (!n || !a->refs || a->refs == ~(NvU64)0 || kind == RefOwner) return 0;
    ++*n;
    ++a->refs;
    return 1;
}

static int retain(void *handle, RefKind kind)
{
    neko_nv_page_registry_lock();
    int ok = retain_locked(find_handle_locked(handle), kind);
    neko_nv_page_registry_unlock();
    return ok;
}

// Caller holds registry lock; unpublish before unlocking, then release the
// actual VMM/PMM backing outside this lock.
static Allocation *retire_locked(Allocation *a)
{
    if (a->refs) return NULL;
    // Inconsistent metadata is not authority to return live backing. A
    // kernel map's record and reference must retire together, never alone.
    if (a->mappings || a->kernelRefs || a->ownerRefs || a->explicitRefs || a->testRefs || a->inspectRefs || a->pagePins) {
        // Fail closed without freeing or republishing uncertain backing:
        // later lookup/ref operations refuse, and memory usage reports an
        // inconsistent/quarantined owner rather than reusable RAM.
        a->quarantined = NV_TRUE;
        return NULL;
    }
    Allocation **link = &allocations;
    while (*link && *link != a) link = &(*link)->next;
    if (*link != a) return NULL;
    *link = a->next;
    return a;
}

static void destroy_allocation(Allocation *a)
{
    if (!a) return;
    neko_nv_backing_retire(cookie_token(a->cookie), &a->backing);
    portMemFree(a);
}

static int release(void *handle, RefKind kind, nv_state_t *nv)
{
    // Owner and map refs have their own exact retirement transactions.
    if (kind == RefOwner || kind == RefKernel) return 0;
    int ok = 0;
    Allocation *retired = NULL;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    NvU64 *n = a && a->nativeOwner == nv ? ref_count(a, kind) : NULL;
    if (n && *n) {
        --*n;
        --a->refs;
        retired = retire_locked(a);
        ok = 1;
    }
    neko_nv_page_registry_unlock();
    destroy_allocation(retired);
    return ok;
}

void NV_API_CALL nv_inc_alloc_refcount(void *handle)
{
    if (!retain(handle, RefExplicit))
        neko_nv_log("[nvidia] invalid explicit allocation retain\n");
}

void NV_API_CALL nv_dec_alloc_refcount(nv_state_t *nv, void *handle)
{
    if (!release(handle, RefExplicit, nv))
        neko_nv_log("[nvidia] invalid explicit allocation release\n");
}

NV_STATUS NV_API_CALL nv_get_num_phys_pages(void *handle, NvU32 *count)
{
    if (!count) return NV_ERR_INVALID_ARGUMENT;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    int found = a != NULL;
    if (a) *count = a->count;
    neko_nv_page_registry_unlock();
    return found ? NV_OK : NV_ERR_INVALID_ARGUMENT;
}

NV_STATUS NV_API_CALL nv_get_phys_pages(void *handle, void *pages, NvU32 *count)
{
    const NekoNvHostFrame **out = pages;
    if (!out || !count) return NV_ERR_INVALID_ARGUMENT;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    int found = a != NULL;
    if (a) {
        NvU32 n = *count < a->count ? *count : a->count;
        for (NvU32 i = 0; i < n; ++i) out[i] = &a->frames[i].descriptor;
        *count = n;
    }
    neko_nv_page_registry_unlock();
    return found ? NV_OK : NV_ERR_INVALID_ARGUMENT;
}

// Ownership-scoped analogues of the Linux compound-page reference ABI.
// NUMA/PMA coherent FB is not supported: these calls can only pin existing
// allocator-owned system frames. A put must match a previous get on that
// descriptor, not consume an allocation reference or free some foreign PFN.
NV_STATUS NV_API_CALL os_get_page(NvU64 address)
{
    NvU32 index = 0;
    NV_STATUS status = NV_ERR_INVALID_ADDRESS;
    neko_nv_page_registry_lock();
    Allocation *a = find_frame_locked(address, &index);
    if (a) {
        if (a->refs == ~(NvU64)0 || a->frames[index].pins == ~(NvU32)0)
            status = NV_ERR_INSUFFICIENT_RESOURCES;
        else {
            ++a->frames[index].pins;
            ++a->pagePins;
            ++a->refs;
            status = NV_OK;
        }
    }
    neko_nv_page_registry_unlock();
    return status;
}

NV_STATUS NV_API_CALL os_put_page(NvU64 address)
{
    NvU32 index = 0;
    NV_STATUS status = NV_ERR_INVALID_ADDRESS;
    Allocation *retired = NULL;
    neko_nv_page_registry_lock();
    Allocation *a = find_frame_locked(address, &index);
    if (a) {
        if (!a->frames[index].pins)
            status = NV_ERR_INVALID_STATE;
        else {
            --a->frames[index].pins;
            --a->pagePins;
            --a->refs;
            retired = retire_locked(a);
            status = NV_OK;
        }
    }
    neko_nv_page_registry_unlock();
    destroy_allocation(retired);
    return status;
}

NvU32 NV_API_CALL os_get_page_refcount(NvU64 address)
{
    NvU32 index = 0;
    // The upstream eviction caller compares refcount > compound page count.
    // On an unknown/foreign address the ABI has no error result: fail closed,
    // never imply an unowned frame is free or eligible for eviction/reuse.
    NvU32 result = ~(NvU32)0;
    neko_nv_page_registry_lock();
    Allocation *a = find_frame_locked(address, &index);
    if (a) {
        // Compound heads share the whole block's native retention count.
        // Scatter pages share allocation-wide refs plus their own page pins.
        NvU64 n = a->contiguous ? a->refs : a->refs - a->pagePins + a->frames[index].pins;
        // A sibling pin can retain the entire scatter backing even after all
        // allocation-wide refs drop. The unpinned sibling is still owned RAM.
        if (!n) n = 1;
        if (n < ~(NvU32)0) result = (NvU32)n;
    }
    neko_nv_page_registry_unlock();
    return result;
}

NvU32 NV_API_CALL os_count_tail_pages(NvU64 address)
{
    NvU32 index = 0, result = 0;
    neko_nv_page_registry_lock();
    Allocation *a = find_frame_locked(address, &index);
    if (a) result = a->compoundPages;
    neko_nv_page_registry_unlock();
    // Zero is deliberately not a valid compound size: paired with the max
    // refcount sentinel above, an unknown page cannot pass PMA's reuse check.
    return result;
}

NV_STATUS NV_API_CALL nv_alloc_pages(nv_state_t *nv, NvU32 count, NvU64 pageSize,
    NvBool contiguous, NvU32 cache, NvBool zeroed, NvBool unencrypted, NvS32 node,
    NvU64 *pte, void **handle)
{
    if (!handle) return NV_ERR_INVALID_ARGUMENT;
    *handle = NULL;
    if (!count || !pte) return NV_ERR_INVALID_ARGUMENT;
    // Pinned nv_alloc_pages publishes CPU physical PTEs for deviceless
    // allocations or a device with a real remapping path; a direct path
    // instead requires the actual translated bus address (possibly with
    // a static offset). No live native DMA domain exists yet. Resolve only
    // actual registered adapter identity before any nv dereference, and
    // never present CPU addresses as operational device PTEs. The native
    // low-4GiB CPU allocator is an independent prerequisite; it is NOT a
    // force_dma32_alloc/device address-size grant.
    if (nv) {
        NekoNvAdapterRef ref = {0};
        if (!neko_nv_adapter_hold_native(nv, &ref)) return NV_ERR_INVALID_DEVICE;
        void *pci_handle = NULL;
        const int known = neko_nv_adapter_ref_pci(&ref, &pci_handle) == NEKO_NV_PCI_OK && pci_handle;
        release_adapter(&ref);
        return known ? NV_ERR_NOT_READY : NV_ERR_INVALID_DEVICE;
    }
    if (pageSize != os_page_size || cache != NV_MEMORY_CACHED || node != -1 || unencrypted)
        return NV_ERR_NOT_SUPPORTED;
    NvU32 compoundPages = neko_nv_compound_pages(count, contiguous);
    if (!compoundPages) return NV_ERR_NO_MEMORY;
    // Reserve the stable RM owner identity before acquiring real RAM. It
    // remains unpublished until both backing and descriptors are valid.
    // Failed attempts leave harmless gaps, and no metadata proportional to
    // the requested frames is allocated before native admission.
    neko_nv_page_registry_lock();
    const NvU64 cookie = reserve_cookie_locked(OWNER_COOKIE_TAG, &next_owner_id);
    neko_nv_page_registry_unlock();
    if (!cookie) return NV_ERR_INSUFFICIENT_RESOURCES;
    NekoNvBacking backing = {0};
    if (!neko_nv_backing_acquire(cookie_token(cookie), count, contiguous, 0, &backing))
        return NV_ERR_NO_MEMORY;
    // Neither branch exposes previous frame contents. Count is 32-bit;
    // native metadata arithmetic is 64-bit.
    Allocation *a = portMemAllocNonPaged(sizeof(*a) + (NvU64)count * sizeof(a->frames[0]));
    if (!a) {
        neko_nv_backing_retire(cookie_token(cookie), &backing);
        return NV_ERR_NO_MEMORY;
    }
    portMemSet(a, 0, sizeof(*a));
    a->cookie = cookie;
    a->backing = backing;
    a->base = backing.base;
    if (!a->base || backing.count != count || backing.compound_pages != compoundPages ||
        backing.contiguous != contiguous || backing.low_only || backing.reserved) {
        destroy_allocation(a);
        return NV_ERR_INVALID_STATE;
    }
    a->nativeOwner = nv; // no nonNULL device allocation is admitted above
    a->count = count;
    a->contiguous = contiguous;
    a->compoundPages = compoundPages;
    a->ownerRefs = a->refs = 1;
    for (NvU32 i = 0; i < count; ++i) {
        uint64_t addr = 0;
        if (!neko_nv_backing_frame(cookie_token(a->cookie), &a->backing, i, &addr)) {
            destroy_allocation(a);
            return NV_ERR_INVALID_ADDRESS;
        }
        const NvU64 physicalEnd = (NvU64)1 << 52;
        NvU64 compoundBytes = (NvU64)compoundPages * NEKO_NV_PAGE_SIZE;
        if (!addr || addr >= physicalEnd || (addr & (NEKO_NV_PAGE_SIZE - 1)) != 0 ||
            (contiguous && ((!i && ((addr & (compoundBytes - 1)) || compoundBytes > physicalEnd - addr)) ||
               (i && addr != a->frames[0].descriptor.physical + (NvU64)i * NEKO_NV_PAGE_SIZE)))) {
            destroy_allocation(a);
            return NV_ERR_INVALID_ADDRESS;
        }
        a->frames[i].descriptor.physical = addr;
        a->frames[i].pins = 0;
    }
    neko_nv_page_registry_lock();
    a->next = allocations;
    allocations = a;
    neko_nv_page_registry_unlock();
    for (NvU32 i = 0; i < (contiguous ? 1 : count); ++i)
        pte[i] = a->frames[i].descriptor.physical;
    *handle = cookie_token(a->cookie);
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_free_pages(nv_state_t *nv, NvU32 count, NvBool contiguous,
                                    NvU32 cache, void *handle)
{
    Allocation *retired = NULL;
    NV_STATUS status = NV_ERR_INVALID_ARGUMENT;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    if (a && a->nativeOwner == nv && a->count == count && a->contiguous == contiguous && cache == NV_MEMORY_CACHED) {
        if (!a->ownerRefs)
            status = NV_ERR_INVALID_STATE;
        else {
            a->ownerRefs = 0;
            --a->refs;
            retired = retire_locked(a);
            status = NV_OK;
        }
    }
    neko_nv_page_registry_unlock();
    destroy_allocation(retired);
    return status;
}

static int map_range_valid(const Allocation *a, NvU64 byteOffset, NvU64 bytes)
{
    const NvU64 extent = (NvU64)a->count * os_page_size;
    return bytes && byteOffset < extent && bytes <= extent - byteOffset;
}

void *NV_API_CALL nv_alloc_kernel_mapping(nv_state_t *nv, void *handle, NvU64 index,
                                         NvU32 offset, NvU64 size, void **mapping)
{
    if (!mapping || !valid_cookie(cookie_value(handle), OWNER_COOKIE_TAG) || offset >= os_page_size || !size)
        return NULL;
    // Allocate metadata outside the registry lock (native allocator can
    // grow its heap). No new VMM alias is created: these are CPU views of
    // actual owner-held native WB RAM, not device/user mapping permissions.
    KernelMapping *m = portMemAllocNonPaged(sizeof(*m));
    if (!m) return NULL;
    void *address = NULL;
    NvU64 mapCookie = 0;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    if (a && a->nativeOwner == nv && index < a->count) {
        const NvU64 at = index * os_page_size + offset;
        if (map_range_valid(a, at, size)) mapCookie = reserve_cookie_locked(MAP_COOKIE_TAG, &next_map_id);
        if (mapCookie && retain_locked(a, RefKernel)) {
            m->cookie = mapCookie;
            m->byteOffset = at;
            m->bytes = size;
            m->address = a->base + at;
            m->next = a->mappings;
            a->mappings = m;
            address = m->address;
        }
    }
    neko_nv_page_registry_unlock();
    if (!address) { portMemFree(m); return NULL; }
    *mapping = cookie_token(mapCookie); // publish only the exact new map's own token
    return address;
}

// On the actual last reference the private backing is returned only by the
// native strict #77 retirement. The void pinned ABI cannot consume anything
// on mismatch: validate both owner's and mapping's exact immutable identities
// and the exact returned address (not an arbitrary address within the span).
void NV_API_CALL nv_free_kernel_mapping(nv_state_t *nv, void *handle, void *address, void *mapping)
{
    const NvU64 cookie = cookie_value(mapping);
    KernelMapping *removed = NULL;
    Allocation *retired = NULL;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    if (a && a->nativeOwner == nv && valid_cookie(cookie, MAP_COOKIE_TAG)) {
        KernelMapping **link = &a->mappings;
        while (*link && (*link)->cookie != cookie) link = &(*link)->next;
        KernelMapping *m = *link;
        if (m && m->address == address && map_range_valid(a, m->byteOffset, m->bytes) &&
            m->address == a->base + m->byteOffset && a->kernelRefs && a->refs) {
            *link = m->next;
            removed = m;
            --a->kernelRefs;
            --a->refs;
            retired = retire_locked(a);
        }
    }
    neko_nv_page_registry_unlock();
    if (!removed) {
        neko_nv_log("[nvidia] invalid kernel mapping release\n"); // never log raw values/tokens
        return;
    }
    portMemFree(removed);
    destroy_allocation(retired);
}

int neko_nv_mapping_cpu_frame(void *handle, void *address, void *mapping,
                              uint32_t index, uint64_t *physical)
{
    if (!physical || !valid_cookie(cookie_value(mapping), MAP_COOKIE_TAG)) return 0;
    Allocation *a = NULL;
    const NvU64 cookie = cookie_value(mapping);
    // Acquire our own internal reference before dropping the C registry
    // lock. The lower VMM query must never run under that lock. The caller
    // retains its exact mapping for the duration of use of this metadata.
    neko_nv_page_registry_lock();
    Allocation *candidate = find_handle_locked(handle);
    if (candidate && !candidate->nativeOwner && index < candidate->count) {
        for (KernelMapping *m = candidate->mappings; m; m = m->next) {
            if (m->cookie != cookie || m->address != address ||
                !map_range_valid(candidate, m->byteOffset, m->bytes) ||
                m->address != candidate->base + m->byteOffset) continue;
            const NvU64 pageAt = (NvU64)index * os_page_size;
            if (pageAt < m->byteOffset + m->bytes && pageAt + os_page_size > m->byteOffset &&
                retain_locked(candidate, RefInspect))
                a = candidate;
            break;
        }
    }
    neko_nv_page_registry_unlock();
    if (!a) return 0;
    uint64_t addr = 0;
    const int ok = neko_nv_backing_frame(handle, &a->backing, index, &addr);
    if (!release(handle, RefInspect, NULL) || !ok) return 0;
    *physical = addr;
    return 1;
}

// This is a truthful unavailable device-bound service, not a translation.
// An unknown raw pointer is rejected by the actual registry before reading
// any descriptor field. Valid pending metadata still has no DMA aperture.
static NV_STATUS pending_dma_status(nv_dma_device_t *dev)
{
    if (!dev) return NV_ERR_NOT_READY;
    NekoNvAdapterRef ref = {0};
    NekoNvAdapterView view = {0};
    if (!neko_nv_adapter_hold_dma(dev, &ref)) return NV_ERR_INVALID_DEVICE;
    NV_STATUS status = NV_ERR_NOT_READY;
    if (neko_nv_adapter_ref_view(&ref, &view)) {
        neko_nv_dma_metadata_lock();
        if (view.pending != dev || !state_matches(&view) || !dev->requested.valid)
            status = NV_ERR_INVALID_STATE;
        neko_nv_dma_metadata_unlock();
    }
    release_adapter(&ref);
    return status;
}

NV_STATUS NV_API_CALL nv_dma_map_alloc(nv_dma_device_t *dev, NvU64 count, NvU64 *addresses,
                                        NvBool contiguous, NvBool readOnly, void **handle)
{
    if (!handle || !addresses) return NV_ERR_INVALID_ARGUMENT;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(*handle);
    int valid = a && count == a->count && contiguous == a->contiguous;
    neko_nv_page_registry_unlock();
    if (!valid) return NV_ERR_INVALID_ARGUMENT;
    // A valid requested width or PCI probe is not a DMA grant. No device
    // mapping may overwrite the page array or original allocation handle.
    if (dev) {
        NV_STATUS status = pending_dma_status(dev);
        // Preserve the read-only refusal for valid pending devices without
        // hiding an unknown or invalid descriptor behind that status.
        return status == NV_ERR_NOT_READY && readOnly ? NV_ERR_NOT_SUPPORTED : status;
    }
    return readOnly ? NV_ERR_NOT_SUPPORTED : NV_ERR_NOT_READY;
}

NV_STATUS NV_API_CALL nv_dma_unmap_alloc(nv_dma_device_t *dev, NvU64 count,
                                          NvU64 *addresses, void **handle)
{
    if (!handle || !*handle || !addresses || !count) return NV_ERR_INVALID_ARGUMENT;
    // No device-bound mapping can be created without a platform DMA grant.
    return pending_dma_status(dev);
}

// Exercise the shared width/intersection/range rules with physical host RAM
// and the actual allocation refcounts, using only a test-local aperture.
static NV_STATUS host_range_pin(const HostRangeTest *test, NvU64 count, NvU64 *addresses,
                               NvBool contiguous, NvBool readOnly, void **handle)
{
    if (!handle || !addresses) return NV_ERR_INVALID_ARGUMENT;
    if (readOnly) return NV_ERR_NOT_SUPPORTED;
    DmaRange range;
    if (!test || !intersect_aperture(&test->constraint, test->aperture, &range))
        return NV_ERR_INVALID_ADDRESS;
    HostRangePin *pin = portMemAllocNonPaged(sizeof(*pin));
    if (!pin) return NV_ERR_NO_MEMORY;
    NV_STATUS status = NV_ERR_INVALID_ARGUMENT;
    NvU32 entries = 0;
    Allocation *a = NULL;
    neko_nv_page_registry_lock();
    a = find_handle_locked(*handle);
    if (a && !a->nativeOwner && count == a->count && contiguous == a->contiguous) {
        entries = contiguous ? 1 : a->count;
        const NvU64 bytes = contiguous ? count * os_page_size : os_page_size;
        status = NV_OK;
        // Entire exact actual backing before taking its independent ref or
        // writing any caller output; these are host CPU physical test data.
        for (NvU32 i = 0; i < entries; ++i) if (!range_contains(range, a->frames[i].descriptor.physical, bytes)) {
            status = NV_ERR_INVALID_ADDRESS;
            break;
        }
        if (status == NV_OK && !retain_locked(a, RefTest)) status = NV_ERR_INVALID_STATE;
        if (status == NV_OK) {
            pin->allocation = cookie_token(a->cookie);
            pin->count = a->count;
            pin->test = test;
        }
    }
    neko_nv_page_registry_unlock();
    if (status != NV_OK) { portMemFree(pin); return status; }
    // Private fixture owns an actual RefTest; the immutable record stays
    // live through the CPU physical metadata copy, never an IOVA grant.
    for (NvU32 i = 0; i < entries; ++i)
        addresses[i] = a->frames[i].descriptor.physical;
    *handle = pin;
    return NV_OK;
}

static NV_STATUS host_range_unpin(const HostRangeTest *test, NvU64 count, void **handle)
{
    HostRangePin *pin = handle ? *handle : NULL;
    if (!pin || test != pin->test || count != pin->count) return NV_ERR_INVALID_ARGUMENT;
    if (!release(pin->allocation, RefTest, NULL)) return NV_ERR_INVALID_STATE;
    *handle = NULL;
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
    if (neko_nv_dma_prepare_pending(NULL, 0x176u) != NV_ERR_INVALID_STATE ||
        neko_nv_dma_prepared_request(NULL, &pendingBits, &pendingCeiling) ||
        neko_nv_dma_pending_request(NULL, &pendingBits, &pendingCeiling) ||
        neko_nv_dma_detach_build(NULL) || neko_nv_dma_detach_close(NULL) ||
        pendingBits != 123 || pendingCeiling != 456)
        return 0;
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
static int check_frame_list(void *handle, NvU64 *pte)
{
    // Caller holds an actual native allocation reference throughout. Copy
    // immutable CPU geometry from its exact internal record, not a token cast.
    NvBool contiguous = NV_FALSE;
    NekoNvBacking backing = {0};
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    if (a && a->count == 3 && a->refs) { contiguous = a->contiguous; backing = a->backing; }
    neko_nv_page_registry_unlock();
    if (!backing.identity) return 0;
    NekoNvHostFrame guard = {0};
    const NekoNvHostFrame *out[4] = { &guard, &guard, &guard, &guard };
    NvU32 n = 17;
    if (nv_get_num_phys_pages(NULL, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_num_phys_pages(handle, NULL) != NV_ERR_INVALID_ARGUMENT ||
        nv_get_phys_pages(handle, NULL, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_phys_pages(NULL, out, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_get_phys_pages(handle, out, NULL) != NV_ERR_INVALID_ARGUMENT || out[0] != &guard)
        return 0;
    if (nv_get_num_phys_pages(handle, &n) != NV_OK || n != 3) return 0;
    n = 0;
    if (nv_get_phys_pages(handle, out, &n) != NV_OK || n || out[0] != &guard) return 0;
    n = 1;
    if (nv_get_phys_pages(handle, out, &n) != NV_OK || n != 1 || !out[0] || out[0] == &guard ||
        out[1] != &guard) return 0;
    const NekoNvHostFrame *first = out[0];
    n = ~(NvU32)0;
    if (nv_get_phys_pages(handle, out, &n) != NV_OK || n != 3 ||
        out[0] != first || out[3] != &guard) return 0;
    for (NvU32 i = 0; i < n; ++i) {
        NvU64 expected = contiguous ? pte[0] + i * os_page_size : pte[i];
        uint64_t actual = 0;
        if (!out[i] || out[i] == &guard || out[i]->physical != expected ||
            !neko_nv_backing_frame(handle, &backing, i, &actual) || out[i]->physical != actual)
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
    void *held = owner;
    // Hold an explicit RM reference in addition to the allocation owner.
    nv_inc_alloc_refcount(held);
    NvU8 *p = NULL;
    if (allocation_records_idle() || neko_nv_backing_idle() || !check_frame_list(held, pte)) goto done;
    p = nv_alloc_kernel_mapping(NULL, owner, 0, os_page_size - 1, 2, &cpu);
    if (!p || p[0] || p[1]) goto done;
    p[0] = 0x5a;
    p[1] = 0xa5;
    void *bad = NULL;
    if (nv_alloc_kernel_mapping(NULL, owner, 2, 1, os_page_size, &bad) ||
        nv_alloc_kernel_mapping(NULL, owner, 0, 0, ~(NvU64)0, &bad)) goto done;
    void *candidate = owner;
    // No actual RM device. A real nonmember object is NOT a pending
    // descriptor; neither a NULL device nor that foreign identity may
    // change the original allocation/CPU metadata or grant addresses.
    nv_dma_device_t nonmember = {0};
    if (nv_dma_map_alloc(NULL, 3, addresses, contiguous, NV_FALSE, &candidate) !=
            NV_ERR_NOT_READY ||
        nv_dma_map_alloc(NULL, 3, addresses, contiguous, NV_TRUE, &candidate) !=
            NV_ERR_NOT_SUPPORTED ||
        nv_dma_map_alloc(&nonmember, 3, addresses, contiguous, NV_FALSE, &candidate) !=
            NV_ERR_INVALID_DEVICE ||
        nv_dma_map_alloc(&nonmember, 3, addresses, contiguous, NV_TRUE, &candidate) !=
            NV_ERR_INVALID_DEVICE ||
        nv_dma_unmap_alloc(&nonmember, 3, addresses, &candidate) != NV_ERR_INVALID_DEVICE ||
        nv_dma_unmap_alloc(NULL, 3, addresses, &candidate) != NV_ERR_NOT_READY ||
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
    neko_nv_page_registry_lock();
    Allocation *heldRecord = find_handle_locked(held);
    ok = heldRecord && heldRecord->refs == 1 && heldRecord->explicitRefs == 1 &&
         !heldRecord->kernelRefs && !heldRecord->mappings;
    neko_nv_page_registry_unlock();
    ok = ok && check_frame_list(held, pte);
done:
    if (dma) host_range_unpin(&domain, 3, &dma);
    if (cpu) nv_free_kernel_mapping(NULL, held, p, cpu);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    nv_dec_alloc_refcount(NULL, held);
    return ok;
}

// Fixture-only exact owner/map inventory on a retained native CPU allocation.
// Verify actual record/ref agreement before reading a view after a negative
// release or owner transition; no test assumes stale RAM remains accessible.
static int kernel_identity_state(void *handle, NvU32 ownerRefs, NvU32 kernelRefs)
{
    int ok = 0;
    neko_nv_page_registry_lock();
    Allocation *a = find_handle_locked(handle);
    if (a && !a->nativeOwner && a->ownerRefs == ownerRefs && a->kernelRefs == kernelRefs &&
        a->refs == (NvU64)ownerRefs + kernelRefs && !a->explicitRefs && !a->testRefs && !a->inspectRefs && !a->pagePins) {
        NvU32 seen = 0;
        ok = 1;
        for (KernelMapping *m = a->mappings; m; m = m->next) {
            if (++seen > kernelRefs || !valid_cookie(m->cookie, MAP_COOKIE_TAG) ||
                !map_range_valid(a, m->byteOffset, m->bytes) || m->address != a->base + m->byteOffset) {
                ok = 0;
                break;
            }
        }
        ok = ok && seen == kernelRefs;
    }
    neko_nv_page_registry_unlock();
    return ok;
}

static int check_kernel_identity(NvBool contiguous)
{
    NvU64 pte[3] = {0}, otherPte[3] = {0}, newPte[3] = {0};
    void *owner = NULL, *other = NULL, *fresh = NULL, *held = NULL;
    void *m1 = NULL, *m2 = NULL, *m3 = NULL, *newMap = NULL;
    void *stale1 = NULL, *stale2 = NULL, *stale3 = NULL;
    NvU8 *p1 = NULL, *p2 = NULL, *p3 = NULL, *newCpu = NULL;
    uint64_t frame = 19;
    NvU64 sentinel = 0;
    void *bad = &sentinel;
    NvU32 n = 17;
    int ok = 0;
    if (nv_alloc_pages(NULL, 3, os_page_size, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, pte, &owner) != NV_OK) goto done;
    held = owner;
    if (!valid_cookie(cookie_value(owner), OWNER_COOKIE_TAG) ||
        nv_alloc_pages(NULL, 3, os_page_size, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, otherPte, &other) != NV_OK || other == owner) goto done;
    // Two independent real mappings to the same cross-page CPU VA and a
    // third distinct range. Identical address does not mean identical owner.
    p1 = nv_alloc_kernel_mapping(NULL, held, 0, (NvU32)os_page_size - 1, 2, &m1);
    p2 = nv_alloc_kernel_mapping(NULL, held, 0, (NvU32)os_page_size - 1, 2, &m2);
    p3 = nv_alloc_kernel_mapping(NULL, held, 2, 8, 4, &m3);
    if (!p1 || p1 != p2 || !p3 || p3 == p1 || !m1 || !m2 || !m3 ||
        m1 == m2 || m1 == m3 || m2 == m3 || m1 == owner ||
        !kernel_identity_state(held, 1, 3) || !kernel_identity_state(other, 1, 0)) goto done;
    if (p1[0] || p1[1] || p3[0] ||
        !neko_nv_mapping_cpu_frame(held, p1, m1, 0, &frame) || frame != pte[0] ||
        !neko_nv_mapping_cpu_frame(held, p1, m1, 1, &frame) ||
        frame != (contiguous ? pte[0] + os_page_size : pte[1])) goto done;
    frame = 19;
    if (neko_nv_mapping_cpu_frame(held, p1, m1, 2, &frame) || frame != 19 ||
        neko_nv_mapping_cpu_frame(held, p1 + 1, m1, 0, &frame) || frame != 19 ||
        neko_nv_mapping_cpu_frame(other, p1, m1, 0, &frame) || frame != 19) goto done;
    p1[0] = 0x5a; p1[1] = 0xa5; p3[0] = 0x69;
    if (p2[0] != 0x5a || p2[1] != 0xa5) goto done;

    // Actual control state is genuine but not this deviceless owner. No
    // fake nv_state or user/device mapping authority is used for refusal.
    nv_state_t *ctl = nv_get_ctl_state();
    if (!ctl || nv_alloc_kernel_mapping(ctl, held, 0, 0, 1, &bad) || bad != &sentinel ||
        nv_alloc_kernel_mapping(NULL, m1, 0, 0, 1, &bad) || bad != &sentinel ||
        nv_alloc_kernel_mapping(NULL, held, 3, 0, 1, &bad) || bad != &sentinel ||
        nv_get_num_phys_pages(m1, &n) != NV_ERR_INVALID_ARGUMENT || n != 17 ||
        nv_free_pages(ctl, 3, contiguous, NV_MEMORY_CACHED, held) != NV_ERR_INVALID_ARGUMENT) goto done;
    // Wrong owner, wrong exact VA (even an interior byte), wrong token
    // kind, wrong state and NULL token must consume NONE of the live refs.
    nv_free_kernel_mapping(NULL, other, p1, m1);
    nv_free_kernel_mapping(NULL, held, p1 + 1, m1);
    nv_free_kernel_mapping(NULL, held, p1, m3);
    nv_free_kernel_mapping(NULL, held, p1, held);
    nv_free_kernel_mapping(NULL, held, p1, NULL);
    nv_free_kernel_mapping(ctl, held, p1, m1);
    if (!kernel_identity_state(held, 1, 3) || !kernel_identity_state(other, 1, 0) ||
        p2[0] != 0x5a || p3[0] != 0x69) goto done;

    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) != NV_OK) goto done;
    owner = NULL;
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, held) != NV_ERR_INVALID_STATE ||
        !kernel_identity_state(held, 0, 3)) goto done;
    stale1 = m1;
    nv_free_kernel_mapping(NULL, held, p1, m1);
    if (!kernel_identity_state(held, 0, 2)) goto done;
    m1 = NULL;
    // Replaying the first map (same returned address as the second!) may
    // never retire the actually retained second or third mapping.
    nv_free_kernel_mapping(NULL, held, p2, stale1);
    frame = 19;
    if (neko_nv_mapping_cpu_frame(held, p2, stale1, 1, &frame) || frame != 19 ||
        !neko_nv_mapping_cpu_frame(held, p2, m2, 1, &frame) ||
        frame != (contiguous ? pte[0] + os_page_size : pte[1]) ||
        !kernel_identity_state(held, 0, 2) || p2[0] != 0x5a || p2[1] != 0xa5 || p3[0] != 0x69) goto done;
    stale3 = m3;
    nv_free_kernel_mapping(NULL, held, p3, m3);
    if (!kernel_identity_state(held, 0, 1)) goto done;
    m3 = NULL;
    if (p2[0] != 0x5a || p2[1] != 0xa5) goto done;
    stale2 = m2;
    nv_free_kernel_mapping(NULL, held, p2, m2);
    n = 17;
    if (nv_get_num_phys_pages(held, &n) != NV_ERR_INVALID_ARGUMENT || n != 17) goto done;
    m2 = NULL;
    frame = 19;
    if (neko_nv_mapping_cpu_frame(held, p2, stale2, 0, &frame) || frame != 19) goto done;

    // A real later allocation and map may reuse heap/backing resources,
    // but identities are never recycled. Old cookies cannot name them.
    if (nv_alloc_pages(NULL, 3, os_page_size, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, newPte, &fresh) != NV_OK || fresh == held || fresh == other)
        goto done;
    newCpu = nv_alloc_kernel_mapping(NULL, fresh, 0, 0, 1, &newMap);
    if (!newCpu || !newMap || newMap == stale1 || newMap == stale2 || newMap == stale3 ||
        !kernel_identity_state(fresh, 1, 1) || *newCpu) goto done;
    *newCpu = 0x96;
    bad = &sentinel;
    n = 17;
    if (nv_alloc_kernel_mapping(NULL, held, 0, 0, 1, &bad) || bad != &sentinel ||
        nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, held) != NV_ERR_INVALID_ARGUMENT ||
        nv_get_num_phys_pages(held, &n) != NV_ERR_INVALID_ARGUMENT || n != 17) goto done;
    nv_free_kernel_mapping(NULL, fresh, newCpu, stale1);
    nv_free_kernel_mapping(NULL, held, newCpu, newMap);
    frame = 19;
    if (neko_nv_mapping_cpu_frame(fresh, newCpu, stale1, 0, &frame) || frame != 19 ||
        !neko_nv_mapping_cpu_frame(fresh, newCpu, newMap, 0, &frame) || frame != newPte[0] ||
        !kernel_identity_state(fresh, 1, 1) || *newCpu != 0x96) goto done;
    nv_free_kernel_mapping(NULL, fresh, newCpu, newMap);
    if (!kernel_identity_state(fresh, 1, 0) || !kernel_identity_state(other, 1, 0)) goto done;
    newMap = NULL;
    ok = 1;
done:
    // Only this call's exact returned tokens are ever offered for cleanup.
    // A failed or already-retired token cannot consume someone else's ref.
    if (newMap) nv_free_kernel_mapping(NULL, fresh, newCpu, newMap);
    if (m3) nv_free_kernel_mapping(NULL, held, p3, m3);
    if (m2) nv_free_kernel_mapping(NULL, held, p2, m2);
    if (m1) nv_free_kernel_mapping(NULL, held, p1, m1);
    if (fresh) ok &= nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, fresh) == NV_OK;
    if (other) ok &= nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, other) == NV_OK;
    if (owner) ok &= nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) == NV_OK;
    return ok;
}

int neko_nv_pages_check(void)
{
    if (!neko_nv_pages_idle()) return 0;
    int ok = check_constraints() && check_pages(NV_TRUE) && check_pages(NV_FALSE) &&
        neko_nv_scatter_lease_check() && neko_nv_backing_check() &&
        check_kernel_identity(NV_TRUE) && check_kernel_identity(NV_FALSE);
    // Observe actual retirement on failure as well as on success. No
    // diagnostic may let a retained owner escape its synchronous scope.
    if (!neko_nv_pages_idle()) neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    if (!ok) return 0;
    neko_nv_log("[nvidia] native nonrecycled CPU allocation and kernel mapping identities verified; no DMA grant\n");
    neko_nv_log("[nvidia] native typed compound/scatter CPU backing owner and exact map-frame metadata verified; no DMA grant\n");
    return 1;
}

// Separate signed diagnostic for physical page refs, using only native
// allocations and descriptors. No NUMA node, PCI device or DMA mapping.
static int check_phys_refs_case(NvBool contiguous)
{
    NvU64 pte[3] = {0}, phys[3] = {0};
    const NekoNvHostFrame *frame[3] = {0};
    NvU32 n = 3, compound = contiguous ? 4 : 1;
    void *owner = NULL, *mapping = NULL;
    NvU8 *cpu = NULL;
    int pin0 = 0, pin1 = 0, ok = 0;
    if (nv_alloc_pages(NULL, 3, os_page_size, contiguous, NV_MEMORY_CACHED,
                       NV_TRUE, NV_FALSE, -1, pte, &owner) != NV_OK) return 0;
    void *held = owner;
    if (allocation_records_idle() || neko_nv_backing_idle() ||
        nv_get_phys_pages(held, frame, &n) != NV_OK || n != 3) goto done;
    for (NvU32 i = 0; i < n; ++i) {
        if (!frame[i]) goto done;
        phys[i] = frame[i]->physical;
        if (!phys[i] || os_get_page_refcount(phys[i]) != 1 ||
            os_count_tail_pages(phys[i]) != compound)
            goto done;
    }
    // Unaligned/foreign addresses cannot resolve to a registered physical
    // frame, and a put on an unpinned owned frame cannot consume its owner.
    if (os_get_page(0) != NV_ERR_INVALID_ADDRESS ||
        os_put_page(0) != NV_ERR_INVALID_ADDRESS ||
        os_get_page_refcount(0) != ~(NvU32)0 || os_count_tail_pages(0) != 0 ||
        os_get_page(phys[0] + 1) != NV_ERR_INVALID_ADDRESS ||
        os_get_page_refcount(phys[0] + 1) != ~(NvU32)0 ||
        os_count_tail_pages(phys[0] + 1) != 0 ||
        os_put_page(phys[2]) != NV_ERR_INVALID_STATE)
        goto done;
    // The rounded-up contiguous block owns a fourth buddy frame but that
    // padding is not an exposed allocation descriptor and cannot be pinned.
    if (contiguous &&
        (os_get_page(phys[0] + 3 * os_page_size) != NV_ERR_INVALID_ADDRESS ||
         os_count_tail_pages(phys[0] + 3 * os_page_size) != 0))
        goto done;

    if (os_get_page(phys[0]) != NV_OK) goto done;
    pin0 = 1;
    if (os_get_page(phys[1]) != NV_OK) goto done;
    pin1 = 1;
    if (os_get_page_refcount(phys[0]) != (contiguous ? 3 : 2) ||
        os_get_page_refcount(phys[1]) != (contiguous ? 3 : 2) ||
        os_get_page_refcount(phys[2]) != (contiguous ? 3 : 1) ||
        os_count_tail_pages(phys[1]) != compound)
        goto done;
    if (os_put_page(phys[1]) != NV_OK) goto done;
    pin1 = 0;
    if (os_put_page(phys[1]) != NV_ERR_INVALID_STATE ||
        os_get_page_refcount(phys[0]) != 2 ||
        os_get_page_refcount(phys[1]) != (contiguous ? 2 : 1))
        goto done;

    cpu = nv_alloc_kernel_mapping(NULL, held, 0, 0, 1, &mapping);
    if (!cpu || *cpu || os_get_page_refcount(phys[0]) != 3) goto done;
    *cpu = 0xa5;
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner) != NV_OK) goto done;
    owner = NULL;
    // Already-dropped owner cannot remove the mapping or explicit physical pin.
    if (nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, held) != NV_ERR_INVALID_STATE)
        goto done;
    nv_free_kernel_mapping(NULL, held, cpu, mapping);
    mapping = NULL;
    // Only the explicit physical page reference remains. The actual backing
    // still exists, and a fresh legitimate mapping sees our original byte.
    if (allocation_records_idle() || neko_nv_backing_idle() ||
        os_get_page_refcount(phys[0]) != 1 || os_count_tail_pages(phys[0]) != compound)
        goto done;
    cpu = nv_alloc_kernel_mapping(NULL, held, 0, 0, 1, &mapping);
    if (!cpu || *cpu != 0xa5 || os_get_page_refcount(phys[0]) != 2) goto done;
    nv_free_kernel_mapping(NULL, held, cpu, mapping);
    mapping = NULL;
    if (os_get_page_refcount(phys[0]) != 1 || os_put_page(phys[0]) != NV_OK) goto done;
    pin0 = 0; // last pin retired the allocation and released its backing
    ok = 1;
done:
    if (mapping) nv_free_kernel_mapping(NULL, held, cpu, mapping);
    if (pin1) os_put_page(phys[1]);
    if (pin0) os_put_page(phys[0]);
    if (owner) nv_free_pages(NULL, 3, contiguous, NV_MEMORY_CACHED, owner);
    return ok;
}

int neko_nv_phys_refs_check(void)
{
    if (!neko_nv_pages_idle()) return 0;
    int ok = !neko_nv_compound_pages(0, 0) &&
        neko_nv_compound_pages(3, 0) == 1 && neko_nv_compound_pages(3, 1) == 4 &&
        check_phys_refs_case(NV_TRUE) && check_phys_refs_case(NV_FALSE);
    if (!neko_nv_pages_idle()) neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    return ok;
}

// Native signed low-RAM fixture only (under the C++ integration gate). The
// actual control state is NOT an adapter: it must be rejected before any
// device PTE is published. No manufactured nv_state_t or hardware grant.
static int dma32_check_cpu(void)
{
    int result = neko_nv_dma32_host_check();
    if (result != 1 && result != 2) return 0;
    nv_state_t *ctl = nv_get_ctl_state();
    NvU64 pte[3] = {11, 22, 33};
    void *owner = pte;
    if (!ctl) return 0;
    NV_STATUS refused = nv_alloc_pages(ctl, 3, os_page_size, NV_TRUE, NV_MEMORY_CACHED,
                                       NV_TRUE, NV_FALSE, -1, pte, &owner);
    if (refused == NV_OK) {
        // An unexpected actual allocation is still an owned native record;
        // try its exact CPU-only cleanup, never blindly free a raw pointer.
        if (owner) (void)nv_free_pages(ctl, 3, NV_TRUE, NV_MEMORY_CACHED, owner);
        return 0;
    }
    if (refused != NV_ERR_INVALID_DEVICE || owner || pte[0] != 11 || pte[1] != 22 || pte[2] != 33) return 0;
    return result;
}

int neko_nv_dma32_check(void)
{
    if (!neko_nv_pages_idle()) return 0;
    int result = dma32_check_cpu();
    if (!neko_nv_pages_idle()) neko_nv_bugcheck(NV_ERR_INVALID_STATE);
    if (result != 1 && result != 2) return 0;
    if (result == 1)
        neko_nv_log("[nvidia] native below-4GiB CPU RAM whole-compound and scatter verified; usable high RAM absent; no DMA grant\n");
    else
        neko_nv_log("[nvidia] native below-4GiB CPU RAM whole-compound and scatter verified; usable high RAM present; no DMA grant\n");
    return result;
}
