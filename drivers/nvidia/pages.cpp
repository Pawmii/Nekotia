// Kernel-only, write-back RAM. The PMM supplies contiguous buffers via the HHDM.
// Scatter allocations hold a native owner-bound VA/backing lease. The VMM
// owns retirement and cannot return RAM after an unacknowledged shootdown.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include <neko/firmware_boot.hpp>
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

namespace {
void* allocate_cpu_pages(uint32_t count, int contiguous, bool low_only) {
    if (!count || count > pmm::free_pages()) return nullptr;
    if (contiguous) {
        if (count > (1u << pmm::kMaxOrder)) return nullptr;
        if (!low_only) return pmm::alloc_contiguous(count);
        uint32_t order = 0;
        while ((1u << order) < count) ++order;
        // The actual whole rounded buddy block, not just requested pages,
        // belongs in the low CPU RAM index. No high fallback.
        return pmm::alloc_order_below_4g(order);
    }
    auto* range = static_cast<Range*>(heap::alloc_zeroed(sizeof(Range)));
    if (!range) return nullptr;
    // Actual PMM backing and a unique VA are created by the native service.
    // Never allocate/map/free PMM storage or take its VMM lock while holding
    // the module list lock, and do not invent physical/device addresses.
    auto status = low_only ? vmm::nvidia_ram::acquire_below_4g(&scatter_owner, count, range->lease) :
                             vmm::nvidia_ram::acquire(&scatter_owner, count, range->lease);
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
} // namespace

extern "C" void* neko_nv_pages(uint32_t count, int contiguous) {
    return allocate_cpu_pages(count, contiguous, false);
}
extern "C" void* neko_nv_pages_below_4g(uint32_t count, int contiguous) {
    return allocate_cpu_pages(count, contiguous, true);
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

// Independent actual native lease/arena exercise. Existing 0xd023 also holds
// real RM allocation refs across owner free and cross-page CPU mapping.
extern "C" int neko_nv_scatter_lease_check() {
    using namespace vmm::nvidia_ram;
    uint8_t wrong_owner = 0; // deliberately not the stable owning cookie
    Lease a{}, b{};
    auto retire = [](Lease& l) {
        return !l.id || (release(&scatter_owner, l) == Result::Ok && !l.id && !l.base && !l.pages);
    };
    auto test = [&]() {
        if (acquire(&scatter_owner, 2, a) != Result::Ok || acquire(&scatter_owner, 2, b) != Result::Ok)
            return false;
        if (!a.id || !b.id || a.id == b.id || a.pages != 2 || b.pages != 2 ||
            b.base < a.base + (a.pages + 1) * pmm::kPageSize ||
            vmm::translate(a.base - pmm::kPageSize) != ~uint64_t(0) ||
            vmm::translate(a.base + a.pages * pmm::kPageSize) != ~uint64_t(0)) return false;
        uint64_t p = 19, q = 29;
        Lease altered = a, wrong_release = a;
        ++altered.pages;
        if (physical(&wrong_owner, a, 0, p) != Result::Stale || p != 19 ||
            physical(&scatter_owner, altered, 0, p) != Result::Stale || p != 19 ||
            physical(&scatter_owner, a, 2, p) != Result::Invalid || p != 19 ||
            release(&wrong_owner, wrong_release) != Result::Stale || wrong_release.id != a.id ||
            release(&scatter_owner, altered) != Result::Stale || altered.id != a.id ||
            physical(&scatter_owner, a, 0, p) != Result::Ok ||
            physical(&scatter_owner, b, 0, q) != Result::Ok || !p || !q || p == q ||
            p != vmm::translate(a.base) || q != vmm::translate(b.base)) return false;
        auto* ap = reinterpret_cast<volatile uint8_t*>(a.base);
        auto* bp = reinterpret_cast<volatile uint8_t*>(b.base);
        if (ap[0] || ap[pmm::kPageSize] || bp[0] || bp[pmm::kPageSize]) return false;
        ap[pmm::kPageSize] = 0x5a;
        bp[0] = 0xa5;
        // The native integration-only helper below also exercises ordinary
        // VMM denial directly inside the kernel, without granting new broad
        // VMM mutation exports to the NVIDIA module.
        if (ap[pmm::kPageSize] != 0x5a || bp[0] != 0xa5) return false;
        const Lease stale = a;
        if (!retire(a) || vmm::translate(stale.base) != ~uint64_t(0) ||
            vmm::translate(stale.base + pmm::kPageSize) != ~uint64_t(0)) return false;
        Lease replay = stale;
        p = 19;
        if (release(&scatter_owner, replay) != Result::Stale || replay.id != stale.id ||
            physical(&scatter_owner, stale, 0, p) != Result::Stale || p != 19 ||
            bp[0] != 0xa5 || physical(&scatter_owner, b, 0, p) != Result::Ok || p != q) return false;
        // Same native owner, new incarnation: no stale VA reuse or alias.
        if (acquire(&scatter_owner, 2, a) != Result::Ok || a.id == stale.id ||
            a.base <= b.base || a.base == stale.base) return false;
        p = 19;
        return physical(&scatter_owner, stale, 0, p) == Result::Stale && p == 19 && bp[0] == 0xa5;
    };
    bool ok = test();
    // Release both independent real allocations on every ordinary test exit.
    ok &= retire(a);
    ok &= retire(b);
    if (ok && sysinfo::integration_test_requested()) {
        ok = diagnostic_rollback();
        if (ok) term::write("[nvidia] native owned scatter RAM strict retirement and actual partial-map rollback verified\n");
    }
    return ok;
}

namespace {
bool low_extent(uint64_t physical, uint64_t bytes) {
    return physical && !(physical & (pmm::kPageSize - 1)) && bytes && physical < pmm::kLowRamLimit &&
           bytes <= pmm::kLowRamLimit - physical;
}
bool zero_bytes(const void* storage, uint64_t bytes) {
    const auto* p = static_cast<const uint8_t*>(storage);
    for (uint64_t i = 0; i < bytes; ++i) if (p[i]) return false;
    return true;
}
} // namespace

extern "C" int neko_nv_dma32_host_check() {
    if (!sysinfo::integration_test_requested() || !pmm::diagnostic_low_ram()) return 0;
    constexpr uint32_t count = 3, ordinary_count = 2;
    const uint64_t page = pmm::kPageSize;
    void* contiguous = neko_nv_pages_below_4g(count, 1);
    void* scatter = neko_nv_pages_below_4g(count, 0);
    void* ordinary = neko_nv_pages(ordinary_count, 0);
    bool ok = contiguous && scatter && ordinary;
    const uint64_t scatter_va = reinterpret_cast<uint64_t>(scatter), ordinary_va = reinterpret_cast<uint64_t>(ordinary);
    if (ok) {
        const uint32_t rounded = neko_nv_compound_pages(count, 1);
        const uint64_t base = neko_nv_physical(contiguous, 0, 1), whole = uint64_t(rounded) * page;
        uint64_t low[count]{}, any[ordinary_count]{};
        ok = rounded == 4 && low_extent(base, whole) && !(base & (whole - 1)) &&
             zero_bytes(contiguous, whole) && zero_bytes(scatter, count * page) &&
             zero_bytes(ordinary, ordinary_count * page);
        for (uint32_t i = 0; ok && i < count; ++i) {
            low[i] = neko_nv_physical(scatter, i, 0);
            ok = neko_nv_physical(contiguous, i, 1) == base + i * page && low_extent(low[i], page) &&
                 (low[i] < base || low[i] - base >= whole) &&
                 low[i] == vmm::translate(scatter_va + i * page);
            for (uint32_t j = 0; ok && j < i; ++j) ok = low[i] != low[j];
        }
        // A simultaneous ordinary allocation is an independent owner. It
        // may also use low memory, but must not alias either constrained
        // allocation. Do not claim an ordinary allocation is above 4GiB.
        for (uint32_t i = 0; ok && i < ordinary_count; ++i) {
            any[i] = neko_nv_physical(ordinary, i, 0);
            ok = any[i] && any[i] != ~uint64_t(0) && (any[i] < base || any[i] - base >= whole);
            for (uint32_t j = 0; ok && j < count; ++j) ok = any[i] != low[j];
            for (uint32_t j = 0; ok && j < i; ++j) ok = any[i] != any[j];
        }
        if (ok) {
            auto* a = static_cast<uint8_t*>(contiguous);
            auto* b = static_cast<uint8_t*>(scatter);
            auto* c = static_cast<uint8_t*>(ordinary);
            a[whole - 1] = 0x5a; // actual rounded buddy padding, not vendor-visible frame metadata
            b[page - 1] = 0xa5; b[page] = 0x96; c[0] = 0x69;
            ok = a[whole - 1] == 0x5a && b[page - 1] == 0xa5 && b[page] == 0x96 && c[0] == 0x69 &&
                 neko_nv_physical(scatter, count, 0) == ~uint64_t(0);
        }
    }
    if (ordinary) neko_nv_release_pages(ordinary, ordinary_count, 0);
    if (scatter) neko_nv_release_pages(scatter, count, 0);
    if (contiguous) neko_nv_release_pages(contiguous, count, 1);
    // Both actual scatter ranges underwent native checked TLB retirement.
    if (scatter_va) for (uint32_t i = 0; i < count; ++i)
        ok &= vmm::translate(scatter_va + i * page) == ~uint64_t(0);
    if (ordinary_va) for (uint32_t i = 0; i < ordinary_count; ++i)
        ok &= vmm::translate(ordinary_va + i * page) == ~uint64_t(0);
    pmm::LowRamStats stats{};
    const bool consistent = pmm::diagnostic_low_ram();
    if (!ok || !consistent || !pmm::low_ram_stats(stats) || !stats.total_below) return 0;
    // Report actual PMM usable inventory and separately whether any high
    // frames are currently free. In a low-only guest do not claim a proof
    // using mixed low/high availability or facts about the physical host.
    term::write(stats.free_above ? "[nvidia] real PMM free RAM at/above 4GiB present after low-RAM check\n" :
                                   "[nvidia] real PMM free RAM at/above 4GiB absent after low-RAM check\n");
    return stats.total_above ? 2 : 1;
}
