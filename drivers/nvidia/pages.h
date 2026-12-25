#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NEKO_NV_PAGE_SIZE 4096u
// Native, kernel-only equivalent of a page handle. RM hands out *pointers*
// to these descriptors, not physical addresses or pointers to page contents.
// Borrowed until the last allocation reference is dropped; not Linux struct page.
// The RM allocation and CPU kernel-map handles themselves are now separate
// opaque nonreused identities, never pointers to these internal records.
typedef struct {
    uint64_t physical;
} NekoNvHostFrame;

// Private native CPU backing lease. A trusted owning record retains this
// exact tuple until release. Owner is an opaque stable kernel consumer
// cookie (never dereferenced); lease identity is monotonic, never recycled.
// Compound and scatter backing both require the exact owner and geometry.
// Low placement is CPU RAM only; no DMA/device/user authorization.
typedef struct {
    uint64_t identity;
    void *base;
    uint32_t count, compound_pages;
    uint8_t contiguous, low_only;
    uint16_t reserved;
} NekoNvBacking;
int neko_nv_backing_acquire(const void *owner, uint32_t count, int contiguous,
                            int low_only, NekoNvBacking *out);
// On refusal leaves output untouched. Only requested pages, never padding.
int neko_nv_backing_frame(const void *owner, const NekoNvBacking *lease,
                          uint32_t index, uint64_t *physical);
// Exact release clears lease on success. On mismatch no backing is freed.
// Uncertain native scatter retirement is fail-stop with backing retained.
int neko_nv_backing_release(const void *owner, NekoNvBacking *lease);
// An already-unpublished RM owner must release its exact backing; failure
// here is an internal invariant fault, never an excuse to free by address.
void neko_nv_backing_retire(const void *owner, NekoNvBacking *lease);
// Snapshot actual CPU-frame metadata for a retained, exact RM kernel mapping.
// Caller holds the mapping until done; frame must intersect its byte span.
// No general VA translation, no device/PFN import or user grant.
int neko_nv_mapping_cpu_frame(void *allocation, void *address, void *mapping,
                              uint32_t index, uint64_t *physical);
int neko_nv_backing_check(void);
// Physical compound geometry of the native allocation (including buddy
// padding, which is never handed out as an independently owned frame).
uint32_t neko_nv_compound_pages(uint32_t count, int contiguous);
// Serialize the private C allocation/frame reference registry. Do not
// allocate/free PMM backing or call VMM while holding this lock.
void neko_nv_page_registry_lock(void);
void neko_nv_page_registry_unlock(void);
// Separate native lock for the actual pending adapter width metadata.
// Never take registry/PCI/display/allocator locks or log while held.
void neko_nv_dma_metadata_lock(void);
void neko_nv_dma_metadata_unlock(void);
// Snapshot of published allocator-backed system RAM, not GPU VRAM or a
// general system memory-availability report. In-flight returns to PMM are
// not a reusable page pool. The direct-release allocator retains no idle
// private backing after the final reference.
typedef struct {
    uint64_t live_backing_bytes;
    uint64_t physically_pinned_bytes; // whole backing retained by >=1 physical-page pin
    uint64_t unused_pool_bytes;
} NekoNvPageUsage;
int neko_nv_page_usage(NekoNvPageUsage *out);
// Serialized consumer snapshots only, not an admission/drain operation.
// Backing covers all native ranges (including retirement in progress) and
// the native scatter consumer; pages also covers the C allocation owners.
int neko_nv_backing_idle(void);
int neko_nv_pages_idle(void);
int neko_nv_pages_check(void);
int neko_nv_scatter_lease_check(void);
// Integration-only actual low PMM and host placement check. 1: usable high
// RAM absent, 2: actual usable high RAM present, 0: refusal/invariant error.
int neko_nv_dma32_host_check(void);
int neko_nv_dma32_check(void);
int neko_nv_phys_refs_check(void);

#ifdef __cplusplus
}
#endif
