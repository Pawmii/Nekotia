// Kernel-only, write-back RAM. The PMM supplies contiguous buffers via the HHDM.
// Scatter allocations own a contiguous kernel VA and independent physical frames.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "pages.h"

using namespace neko;

namespace {
static_assert(pmm::kPageSize == NEKO_NV_PAGE_SIZE);
constexpr uint64_t kBegin = 0xffffd90000000000ull;
constexpr uint64_t kEnd = 0xffffda0000000000ull;

struct Range {
    uint64_t base, end;
    Range* next;
};
sync::SpinLock lock{};
Range* ranges;
}

extern "C" void* neko_nv_pages(uint32_t count, int contiguous) {
    if (!count || count > pmm::free_pages()) return nullptr;
    if (contiguous) {
        if (count > (1u << pmm::kMaxOrder)) return nullptr;
        return pmm::alloc_contiguous(count);
    }
    auto* range = static_cast<Range*>(heap::alloc(sizeof(Range)));
    if (!range) return nullptr;
    uint64_t bytes = uint64_t(count) * pmm::kPageSize;
    sync::ScopedLock guard(lock);
    Range** link = &ranges;
    uint64_t base = kBegin;
    while (*link && (*link)->base - base < bytes) {
        base = (*link)->end;
        link = &(*link)->next;
    }
    if (bytes > kEnd - base || !vmm::map_fresh(base, bytes, vmm::PageFlags::Write)) {
        heap::free(range);
        return nullptr;
    }
    *range = {base, base + bytes, *link};
    *link = range;
    return reinterpret_cast<void*>(base);
}

extern "C" uint64_t neko_nv_physical(void* base, uint32_t index, int contiguous) {
    auto* p = static_cast<uint8_t*>(base) + uint64_t(index) * pmm::kPageSize;
    return contiguous ? pmm::virt_to_phys(p) : vmm::translate(reinterpret_cast<uint64_t>(p));
}

extern "C" void neko_nv_release_pages(void* base, uint32_t count, int contiguous) {
    if (contiguous) {
        pmm::free_contiguous(base, count);
        return;
    }
    sync::ScopedLock guard(lock);
    Range** link = &ranges;
    while (*link && (*link)->base != reinterpret_cast<uint64_t>(base)) link = &(*link)->next;
    Range* range = *link;
    if (!range || range->end - range->base != uint64_t(count) * pmm::kPageSize)
        panic("invalid NVIDIA page range");
    for (uint64_t p = range->base; p < range->end; p += pmm::kPageSize) {
        uint64_t physical = vmm::translate(p);
        if (!vmm::unmap(p)) panic("missing NVIDIA page");
        pmm::free_page(pmm::phys_to_virt(physical));
    }
    *link = range->next;
    heap::free(range);
}
