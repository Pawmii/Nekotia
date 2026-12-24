// Kernel-only, write-back RAM. The PMM supplies contiguous buffers via the HHDM.
// Scatter allocations hold a native owner-bound VA/backing lease. The VMM
// owns retirement and cannot return RAM after an unacknowledged shootdown.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "pages.h"

using namespace neko;

namespace {
static_assert(pmm::kPageSize == NEKO_NV_PAGE_SIZE);
// Separate from the RM allocation registry: this module cookie identifies
// the trusted CPU-only scatter allocator, not an adapter, client or DMA grant.
uint8_t scatter_owner;
struct Range {
    vmm::nvidia_ram::Lease lease;
    Range* next;
    bool releasing;
};
sync::SpinLock lock{};
sync::SpinLock registry_lock{};
Range* ranges;
}

extern "C" uint32_t neko_nv_compound_pages(uint32_t count, int contiguous) {
    if (!count) return 0;
    if (!contiguous) return 1; // native scatter owner holds actual order-0 frames
    if (count > (1u << pmm::kMaxOrder)) return 0;
    // PMM alloc_contiguous rounds to a buddy block of exactly this order.
    uint32_t frames = 1;
    while (frames < count) frames <<= 1;
    return frames;
}
extern "C" void neko_nv_page_registry_lock() { registry_lock.lock(); }
extern "C" void neko_nv_page_registry_unlock() { registry_lock.unlock(); }

extern "C" void* neko_nv_pages(uint32_t count, int contiguous) {
    if (!count || count > pmm::free_pages()) return nullptr;
    if (contiguous) {
        if (count > (1u << pmm::kMaxOrder)) return nullptr;
        return pmm::alloc_contiguous(count);
    }
    auto* range = static_cast<Range*>(heap::alloc_zeroed(sizeof(Range)));
    if (!range) return nullptr;
    // Actual PMM backing and a unique VA are created by the native service.
    // Never allocate/map/free PMM storage or take its VMM lock while holding
    // the module list lock, and do not invent physical/device addresses.
    auto status = vmm::nvidia_ram::acquire(&scatter_owner, count, range->lease);
    if (status != vmm::nvidia_ram::Result::Ok) {
        // Native quarantine retains all affected frames/table storage and VA;
        // the void RM free ABI cannot represent an unsafe partial lifetime.
        if (status == vmm::nvidia_ram::Result::Quarantined)
            panic("NVIDIA scatter allocation quarantined");
        heap::free(range);
        return nullptr;
    }
    if (!range->lease.id || !range->lease.base || range->lease.pages != count)
        panic("invalid native NVIDIA scatter lease");
    {
        sync::ScopedLock guard(lock);
        range->next = ranges;
        ranges = range;
    }
    return reinterpret_cast<void*>(range->lease.base);
}

extern "C" uint64_t neko_nv_physical(void* base, uint32_t index, int contiguous) {
    if (contiguous) {
        auto* p = static_cast<uint8_t*>(base) + uint64_t(index) * pmm::kPageSize;
        return pmm::virt_to_phys(p);
    }
    vmm::nvidia_ram::Lease lease{};
    {
        sync::ScopedLock guard(lock);
        for (const auto* range = ranges; range; range = range->next) {
            if (range->lease.base != reinterpret_cast<uint64_t>(base)) continue;
            if (!range->releasing && index < range->lease.pages) lease = range->lease;
            break;
        }
    }
    uint64_t physical = ~uint64_t(0);
    // Lookup can race a trusted owner retiring its range; the native lease
    // rejects the retired incarnation. Never derive a PFN from a stale VA.
    // This is CPU-physical metadata for owned RAM, NOT a device address.
    if (lease.id && vmm::nvidia_ram::physical(&scatter_owner, lease, index, physical) ==
            vmm::nvidia_ram::Result::Ok) return physical;
    return ~uint64_t(0);
}

extern "C" void neko_nv_release_pages(void* base, uint32_t count, int contiguous) {
    if (contiguous) {
        pmm::free_contiguous(base, count);
        return;
    }
    Range* range = nullptr;
    vmm::nvidia_ram::Lease lease{};
    {
        sync::ScopedLock guard(lock);
        for (auto* candidate = ranges; candidate; candidate = candidate->next)
            if (candidate->lease.base == reinterpret_cast<uint64_t>(base)) { range = candidate; break; }
        if (!range || range->releasing || range->lease.pages != count)
            panic("invalid NVIDIA scatter page range");
        // Block new metadata lookups/duplicate release while the native VMM
        // retires this range; keep its module owner until acknowledgement.
        range->releasing = true;
        lease = range->lease;
    }
    // The native range owns both the alias and data frames. It releases them
    // only after local and all-CPU strict checked invalidation, and retains
    // any uncertain backing/table pages in a quarantine. Do not translate,
    // directly unmap arbitrary VAs, or return physical pages here.
    if (vmm::nvidia_ram::release(&scatter_owner, lease) != vmm::nvidia_ram::Result::Ok ||
        lease.id || lease.base || lease.pages)
        panic("NVIDIA scatter lease retirement failed; backing retained");
    {
        sync::ScopedLock guard(lock);
        auto** link = &ranges;
        while (*link && *link != range) link = &(*link)->next;
        if (!*link || !range->releasing) panic("lost NVIDIA scatter owner");
        *link = range->next;
    }
    heap::free(range);
}
