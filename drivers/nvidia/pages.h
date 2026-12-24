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

void *neko_nv_pages(uint32_t count, int contiguous);
// CPU-only placement of actual owned RAM, whole rounded contiguous backing
// or each scatter frame below 4GiB. No DMA/address-domain authorization.
void *neko_nv_pages_below_4g(uint32_t count, int contiguous);
void neko_nv_release_pages(void *base, uint32_t count, int contiguous);
uint64_t neko_nv_physical(void *base, uint32_t index, int contiguous);
// Physical compound geometry of the native allocation (including buddy
// padding, which is never handed out as an independently owned frame).
uint32_t neko_nv_compound_pages(uint32_t count, int contiguous);
// Serialize the private C allocation/frame reference registry. Do not
// allocate/free PMM backing or call VMM while holding this lock.
void neko_nv_page_registry_lock(void);
void neko_nv_page_registry_unlock(void);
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
