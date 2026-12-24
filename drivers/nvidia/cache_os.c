// Exact pinned 620.73.04 x86 status contract, not a cache implementation.
#include <nv.h>
#include <os-interface.h>
#include <osapi.h>
#include "bridge.h"
#include "cache_os.h"

#if !NVCPU_IS_X86_64 || NVCPU_IS_AARCH64 || !defined(NV_LINUX)
#error "Review native cache maintenance contract for the actual vendor target"
#endif

// kernel-open/nvidia/os-interface.c implements both whole-cache interfaces
// only for AARCH64, and returns NV_ERR_NOT_SUPPORTED otherwise. Neither an
// x86 CPU feature nor a PCI device inventory is proof of I/O coherence.
// Do not execute a global WBINVD, fake NV_OK, or substitute an SFENCE here.
NV_STATUS NV_API_CALL os_flush_cpu_cache_all(void)
{
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_flush_user_cache(void)
{
    return NV_ERR_NOT_SUPPORTED;
}

// Important: memdescFlushCpuCaches ignores osFlushCpuCache's return on the
// cached, non-snoop path. Such mappings must remain inadmissible in the
// actual native DMA service until cache maintenance and I/O coherence are
// proven. The current domain-unbound allocation mapper denies every DMA
// grant. nv_dma_cache_invalidate is a separate void ABI: its upstream x86
// no-op assumes known-coherent supported hardware with no SWIOTLB bounce
// buffering. Leave it unresolved here; never turn a missing mapping service
// into a successful no-op. No peer/BAR DMA address passthrough is permitted.
// The existing platform provider's WC SFENCE has its exact narrower contract.
int neko_nv_cache_check(void)
{
    // The real pinned os.c wrapper is a direct call with no RM object
    // dependencies. The user-cache control path itself requires an actual
    // authorized Memory/MEMORY_DESCRIPTOR object, so only its OS callback
    // status is exercised. There is no synthetic DMA map or GPU state.
    if (os_flush_cpu_cache_all() != NV_ERR_NOT_SUPPORTED ||
        osFlushCpuCache() != NV_ERR_NOT_SUPPORTED ||
        os_flush_user_cache() != NV_ERR_NOT_SUPPORTED)
        return 0;
    neko_nv_log("[nvidia] x86 whole-CPU/user cache flush unavailable; no cache flush or DMA grant\n");
    return 1;
}
