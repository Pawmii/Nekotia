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
    const void* owner;
    NekoNvBacking backing;
    uint64_t first_physical; // stored only at real PMM compound acquisition
    vmm::nvidia_ram::Lease scatter;
    Range* next;
    bool releasing;
};
sync::SpinLock lock{};
sync::SpinLock registry_lock{};
sync::SpinLock dma_metadata_lock{}; // pending request metadata only, never CPU backing
Range* ranges;
uint64_t next_identity = 1; // under lock; exhaustion refuses, never recycles

bool empty(const NekoNvBacking& b) {
    return !b.identity && !b.base && !b.count && !b.compound_pages &&
           !b.contiguous && !b.low_only && !b.reserved;
}
bool same(const NekoNvBacking& a, const NekoNvBacking& b) {
    return a.identity == b.identity && a.base == b.base && a.count == b.count &&
           a.compound_pages == b.compound_pages && a.contiguous == b.contiguous &&
           a.low_only == b.low_only && a.reserved == b.reserved;
}
Range* find_locked(const void* owner, const NekoNvBacking& backing) {
    if (!owner || !backing.identity) return nullptr;
    for (auto* range = ranges; range; range = range->next)
        if (range->owner == owner && !range->releasing && same(range->backing, backing)) return range;
    return nullptr;
}

bool frame_extent(uint64_t physical, uint64_t bytes, bool low) {
    const uint64_t end = low ? pmm::kLowRamLimit : (1ull << 52);
    return physical && !(physical & (pmm::kPageSize - 1)) && bytes &&
           physical < end && bytes <= end - physical;
}
} // namespace

extern "C" uint32_t neko_nv_compound_pages(uint32_t count, int contiguous) {
    if (!count) return 0;
    if (!contiguous) return 1; // native scatter owner holds actual order-0 frames
    if (count > (1u << pmm::kMaxOrder)) return 0;
    uint32_t frames = 1;
    while (frames < count) frames <<= 1;
    return frames;
}
extern "C" void neko_nv_page_registry_lock() { registry_lock.lock(); }
extern "C" void neko_nv_page_registry_unlock() { registry_lock.unlock(); }
extern "C" void neko_nv_dma_metadata_lock() { dma_metadata_lock.lock(); }
extern "C" void neko_nv_dma_metadata_unlock() { dma_metadata_lock.unlock(); }

extern "C" int neko_nv_backing_acquire(const void* owner, uint32_t count, int contiguous,
                                       int low_only, NekoNvBacking* out) {
    if (!owner || !out || !empty(*out) || (contiguous != 0 && contiguous != 1) ||
        (low_only != 0 && low_only != 1) || !count || count > pmm::free_pages()) return 0;
    uint32_t compound = neko_nv_compound_pages(count, contiguous);
    if (!compound) return 0;
    auto* range = static_cast<Range*>(heap::alloc_zeroed(sizeof(Range)));
    if (!range) return 0;
    // Consume a distinct identity before allocation; failed attempts leave
    // harmless gaps. The opaque owner cookie is never dereferenced.
    uint64_t identity = 0;
    {
        sync::ScopedLock guard(lock);
        if (next_identity != ~uint64_t(0)) identity = next_identity++;
    }
    if (!identity) { heap::free(range); return 0; }
    range->owner = owner;
    range->backing = {identity, nullptr, count, compound, uint8_t(contiguous), uint8_t(low_only), 0};
    if (contiguous) {
        uint32_t order = 0;
        while ((1u << order) < compound) ++order;
        void* base = low_only ? pmm::alloc_order_below_4g(order) : pmm::alloc_contiguous(count);
        if (!base) { heap::free(range); return 0; }
        // Only the actual PMM return, never a caller-supplied VA, is converted.
        const uint64_t first = pmm::virt_to_phys(base), whole = uint64_t(compound) * pmm::kPageSize;
        if (!frame_extent(first, whole, low_only) || (first & (whole - 1))) {
            pmm::free_contiguous(base, count);
            heap::free(range);
            return 0;
        }
        range->backing.base = base;
        range->first_physical = first;
    } else {
        auto status = low_only ? vmm::nvidia_ram::acquire_below_4g(&scatter_owner, count, range->scatter) :
                                 vmm::nvidia_ram::acquire(&scatter_owner, count, range->scatter);
        if (status != vmm::nvidia_ram::Result::Ok) {
            if (status == vmm::nvidia_ram::Result::Quarantined)
                panic("NVIDIA scatter allocation quarantined");
            heap::free(range);
            return 0;
        }
        if (!range->scatter.id || !range->scatter.base || range->scatter.pages != count)
            panic("invalid native NVIDIA scatter lease");
        range->backing.base = reinterpret_cast<void*>(range->scatter.base);
    }
    {
        sync::ScopedLock guard(lock);
        range->next = ranges;
        ranges = range;
    }
    // Only the returned lease permits queries and release. No caller can
    // substitute a raw base/count or change mode/low geometry.
    *out = range->backing;
    return 1;
}

extern "C" int neko_nv_backing_frame(const void* owner, const NekoNvBacking* backing,
                                     uint32_t index, uint64_t* out) {
    if (!backing || !out) return 0;
    vmm::nvidia_ram::Lease scatter{};
    bool low = false;
    {
        sync::ScopedLock guard(lock);
        const auto* range = find_locked(owner, *backing);
        if (!range || index >= range->backing.count) return 0;
        low = range->backing.low_only;
        if (range->backing.contiguous) {
            const uint64_t physical = range->first_physical + uint64_t(index) * pmm::kPageSize;
            if (!frame_extent(physical, pmm::kPageSize, low)) return 0;
            *out = physical;
            return 1;
        }
        scatter = range->scatter;
    }
    uint64_t physical = 0;
    // Native VMM rejects a retired exact lease. Callers must retain their
    // CPU backing ownership throughout use of the metadata; no IOVA here.
    if (vmm::nvidia_ram::physical(&scatter_owner, scatter, index, physical) !=
        vmm::nvidia_ram::Result::Ok || !frame_extent(physical, pmm::kPageSize, low)) return 0;
    *out = physical;
    return 1;
}

extern "C" int neko_nv_backing_release(const void* owner, NekoNvBacking* backing) {
    if (!backing) return 0;
    Range* range = nullptr;
    {
        sync::ScopedLock guard(lock);
        range = find_locked(owner, *backing);
        if (!range) return 0;
        range->releasing = true;
    }
    // No caller-provided raw base/count or derived PFN. Keep the real owner
    // in the registry until the backing release actually completes.
    if (range->backing.contiguous) {
        pmm::free_contiguous(range->backing.base, range->backing.count);
    } else {
        auto scatter = range->scatter;
        // VMM owns alias + frames; no physical reuse until strict checked
        // local/all-CPU invalidation. A quarantine is fail-stop, not success.
        if (vmm::nvidia_ram::release(&scatter_owner, scatter) != vmm::nvidia_ram::Result::Ok ||
            scatter.id || scatter.base || scatter.pages)
            panic("NVIDIA scatter lease retirement failed; backing retained");
        // Preserve the old actual withdrawal test for EVERY retired scatter
        // owner in integration (including GSP and last physical-page pin),
        // but use the exact retiring record rather than a caller's raw VA.
        // Native arena VAs are never recycled. This only reads page tables;
        // checked invalidation and safe PMM return are owned by release().
        if (sysinfo::integration_test_requested()) {
            const uint64_t va = range->scatter.base;
            for (uint32_t i = 0; i < range->scatter.pages; ++i)
                if (vmm::translate(va + uint64_t(i) * pmm::kPageSize) != ~uint64_t(0))
                    panic("NVIDIA retired scatter arena still mapped");
        }
    }
    {
        sync::ScopedLock guard(lock);
        auto** link = &ranges;
        while (*link && *link != range) link = &(*link)->next;
        if (!*link || !range->releasing) panic("lost NVIDIA backing owner");
        *link = range->next;
    }
    *backing = {};
    heap::free(range);
    return 1;
}

extern "C" int neko_nv_backing_idle() {
    bool idle;
    {
        sync::ScopedLock guard(lock);
        idle = !ranges; // any record, including releasing, still counts
    }
    // No module lock held across the native VMM lock. These snapshots are
    // only conclusive after the caller's actual serialized operation ends.
    const bool native_idle = vmm::nvidia_ram::consumer_records_idle(&scatter_owner);
    return idle && native_idle;
}

extern "C" void neko_nv_backing_retire(const void* owner, NekoNvBacking* backing) {
    if (!neko_nv_backing_release(owner, backing))
        panic("NVIDIA backing owner retirement invariant failed; backing retained");
}

// Independent actual native lease/arena exercise. Existing 0xd023 also holds
// real RM allocation refs across owner free and cross-page CPU mapping.
extern "C" int neko_nv_scatter_lease_check() {
    using namespace vmm::nvidia_ram;
    uint8_t wrong_owner = 0; // deliberately not the stable owning cookie
    if (!consumer_records_idle(&scatter_owner) || !consumer_records_idle(&wrong_owner)) return 0;
    Lease a{}, b{};
    auto retire = [](Lease& l) {
        return !l.id || (release(&scatter_owner, l) == Result::Ok && !l.id && !l.base && !l.pages);
    };
    auto test = [&]() {
        if (acquire(&scatter_owner, 2, a) != Result::Ok || acquire(&scatter_owner, 2, b) != Result::Ok)
            return false;
        if (consumer_records_idle(&scatter_owner) || !consumer_records_idle(&wrong_owner) ||
            !a.id || !b.id || a.id == b.id || a.pages != 2 || b.pages != 2 ||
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
        if (!retire(a) || consumer_records_idle(&scatter_owner) ||
            vmm::translate(stale.base) != ~uint64_t(0) ||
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
    // Even an acquisition that returned an empty lease may have quarantined
    // a record. Do not treat that as successful retirement of its owner.
    if (!consumer_records_idle(&scatter_owner) || !consumer_records_idle(&wrong_owner))
        panic("NVIDIA scatter diagnostic retained a native owner");
    if (ok && sysinfo::integration_test_requested()) {
        ok = diagnostic_rollback();
        if (ok) term::write("[nvidia] native owned scatter RAM strict retirement and actual partial-map rollback verified\n");
    }
    return ok;
}

namespace {
bool denied(const void* owner, NekoNvBacking altered) {
    const NekoNvBacking before = altered;
    uint64_t frame = 19;
    return !neko_nv_backing_frame(owner, &altered, 0, &frame) && frame == 19 &&
           !neko_nv_backing_release(owner, &altered) && same(before, altered);
}
bool wrong_backing(const void* owner, const void* wrong, const NekoNvBacking& a,
                   const NekoNvBacking& b) {
    if (!denied(wrong, a)) return false;
    NekoNvBacking m = a;
    m.identity = b.identity;
    if (!denied(owner, m)) return false;
    m = a; m.base = b.base;
    if (!denied(owner, m)) return false;
    m = a; ++m.count;
    if (!denied(owner, m)) return false;
    m = a; ++m.compound_pages;
    if (!denied(owner, m)) return false;
    m = a; m.contiguous ^= 1;
    if (!denied(owner, m)) return false;
    m = a; m.low_only ^= 1;
    if (!denied(owner, m)) return false;
    m = a; m.reserved = 1;
    if (!denied(owner, m)) return false;
    uint64_t frame = 19;
    return !neko_nv_backing_frame(owner, &a, a.count, &frame) && frame == 19;
}
bool retire_checked(const void* owner, NekoNvBacking& lease) {
    if (empty(lease)) return true;
    const auto stale = lease;
    if (!neko_nv_backing_release(owner, &lease) || !empty(lease) || !denied(owner, stale)) return false;
    if (!stale.contiguous) {
        const uint64_t va = reinterpret_cast<uint64_t>(stale.base);
        for (uint32_t i = 0; i < stale.count; ++i)
            if (vmm::translate(va + uint64_t(i) * pmm::kPageSize) != ~uint64_t(0)) return false;
    }
    return true;
}

bool backing_case(int contiguous) {
    if (!neko_nv_backing_idle()) return false;
    uint8_t owner_a = 0, owner_b = 0;
    NekoNvBacking a{}, b{};
    bool ok = [&]() {
        if (!neko_nv_backing_acquire(&owner_a, 3, contiguous, 0, &a) ||
            !neko_nv_backing_acquire(&owner_b, 3, contiguous, 0, &b) ||
            neko_nv_backing_idle() || !a.identity || !b.identity ||
            a.identity == b.identity || a.base == b.base ||
            a.compound_pages != (contiguous ? 4u : 1u) ||
            !wrong_backing(&owner_a, &owner_b, a, b) ||
            !wrong_backing(&owner_b, &owner_a, b, a)) return false;
        // A live output cannot be overwritten by another acquire.
        const auto prior = a;
        if (neko_nv_backing_acquire(&owner_a, 1, contiguous, 0, &a) || !same(prior, a)) return false;
        uint64_t p = 0, q = 0;
        if (!neko_nv_backing_frame(&owner_a, &a, 2, &p) ||
            !neko_nv_backing_frame(&owner_b, &b, 2, &q) || p == q) return false;
        auto* ap = static_cast<uint8_t*>(a.base);
        auto* bp = static_cast<uint8_t*>(b.base);
        // Independent comparison with known live own backing only. Never
        // use a caller's raw address as authority to query or release RAM.
        const uint64_t off = 2 * pmm::kPageSize;
        if (p != (contiguous ? pmm::virt_to_phys(ap + off) : vmm::translate(reinterpret_cast<uint64_t>(ap + off))) ||
            q != (contiguous ? pmm::virt_to_phys(bp + off) : vmm::translate(reinterpret_cast<uint64_t>(bp + off))) ||
            ap[0] || bp[0]) return false;
        ap[0] = 0x5a; bp[0] = 0xa5;
        const auto stale = a;
        if (!retire_checked(&owner_a, a) ||
            !neko_nv_backing_acquire(&owner_a, 3, contiguous, 0, &a) ||
            a.identity == stale.identity || !denied(&owner_a, stale) ||
            !denied(&owner_b, stale) || !wrong_backing(&owner_a, &owner_b, a, b)) return false;
        uint64_t again = 0;
        // Actual other live owner unaffected by stale/replayed lease;
        // replacement backing is zeroed even if PMM reused the block.
        return bp[0] == 0xa5 && !static_cast<uint8_t*>(a.base)[0] &&
               neko_nv_backing_frame(&owner_b, &b, 2, &again) && again == q;
    }();
    ok &= retire_checked(&owner_a, a);
    ok &= retire_checked(&owner_b, b);
    // A stack owner cookie must not disappear while native records survive.
    if (!neko_nv_backing_idle() || !empty(a) || !empty(b))
        panic("NVIDIA backing diagnostic would retire live owner cookies");
    return ok;
}

bool low_extent(uint64_t physical, uint64_t bytes) {
    return frame_extent(physical, bytes, true);
}
bool zero_bytes(const void* storage, uint64_t bytes) {
    const auto* p = static_cast<const uint8_t*>(storage);
    for (uint64_t i = 0; i < bytes; ++i) if (p[i]) return false;
    return true;
}
} // namespace

extern "C" int neko_nv_backing_check() {
    if (!neko_nv_backing_idle()) return 0;
    uint8_t owner = 0;
    NekoNvBacking empty_out{};
    const bool accepted_bad_request = neko_nv_backing_acquire(nullptr, 1, 1, 0, &empty_out) ||
        neko_nv_backing_acquire(&owner, 0, 1, 0, &empty_out) ||
        neko_nv_backing_acquire(&owner, 1, 2, 0, &empty_out) ||
        neko_nv_backing_acquire(&owner, 1, 1, 2, &empty_out) ||
        neko_nv_backing_acquire(&owner, (1u << pmm::kMaxOrder) + 1, 1, 0, &empty_out);
    // Check the real record lists even after the expected refusal. An empty
    // result would not by itself prove the stack owner's lifetime is over.
    if (!neko_nv_backing_idle() || !empty(empty_out))
        panic("NVIDIA backing refusal retained an unexpected owner");
    return !accepted_bad_request && backing_case(1) && backing_case(0);
}

extern "C" int neko_nv_dma32_host_check() {
    if (!sysinfo::integration_test_requested() || !neko_nv_backing_idle() ||
        !pmm::diagnostic_low_ram()) return 0;
    constexpr uint32_t count = 3, ordinary_count = 2;
    const uint64_t page = pmm::kPageSize;
    uint8_t owner_c = 0, owner_s = 0, owner_o = 0;
    NekoNvBacking contiguous{}, scatter{}, ordinary{};
    bool ok = neko_nv_backing_acquire(&owner_c, count, 1, 1, &contiguous) &&
              neko_nv_backing_acquire(&owner_s, count, 0, 1, &scatter) &&
              neko_nv_backing_acquire(&owner_o, ordinary_count, 0, 0, &ordinary);
    if (ok) {
        const uint32_t rounded = contiguous.compound_pages;
        const uint64_t whole = uint64_t(rounded) * page;
        uint64_t base = 0, low[count]{}, any[ordinary_count]{};
        ok = !neko_nv_backing_idle() && wrong_backing(&owner_c, &owner_s, contiguous, scatter) &&
             wrong_backing(&owner_s, &owner_o, scatter, ordinary) &&
             rounded == 4 && neko_nv_backing_frame(&owner_c, &contiguous, 0, &base) &&
             low_extent(base, whole) && !(base & (whole - 1)) &&
             zero_bytes(contiguous.base, whole) && zero_bytes(scatter.base, count * page) &&
             zero_bytes(ordinary.base, ordinary_count * page);
        const uint64_t scatter_va = reinterpret_cast<uint64_t>(scatter.base);
        for (uint32_t i = 0; ok && i < count; ++i) {
            uint64_t p = 0;
            ok = neko_nv_backing_frame(&owner_c, &contiguous, i, &p) && p == base + i * page &&
                 neko_nv_backing_frame(&owner_s, &scatter, i, &low[i]) && low_extent(low[i], page) &&
                 (low[i] < base || low[i] - base >= whole) &&
                 low[i] == vmm::translate(scatter_va + i * page);
            for (uint32_t j = 0; ok && j < i; ++j) ok = low[i] != low[j];
        }
        // Ordinary placement may also use low memory; prove real independent
        // ownership, not a fabricated high address.
        for (uint32_t i = 0; ok && i < ordinary_count; ++i) {
            ok = neko_nv_backing_frame(&owner_o, &ordinary, i, &any[i]) &&
                 (any[i] < base || any[i] - base >= whole);
            for (uint32_t j = 0; ok && j < count; ++j) ok = any[i] != low[j];
            for (uint32_t j = 0; ok && j < i; ++j) ok = any[i] != any[j];
        }
        if (ok) {
            auto* a = static_cast<uint8_t*>(contiguous.base);
            auto* b = static_cast<uint8_t*>(scatter.base);
            auto* c = static_cast<uint8_t*>(ordinary.base);
            a[whole - 1] = 0x5a; // actual rounded buddy padding, not an exposed frame
            b[page - 1] = 0xa5; b[page] = 0x96; c[0] = 0x69;
            uint64_t frame = 19;
            ok = a[whole - 1] == 0x5a && b[page - 1] == 0xa5 && b[page] == 0x96 && c[0] == 0x69 &&
                 !neko_nv_backing_frame(&owner_s, &scatter, count, &frame) && frame == 19 &&
                 !neko_nv_backing_frame(&owner_c, &contiguous, count, &frame) && frame == 19;
        }
    }
    ok &= retire_checked(&owner_o, ordinary);
    ok &= retire_checked(&owner_s, scatter);
    ok &= retire_checked(&owner_c, contiguous);
    if (!neko_nv_backing_idle() || !empty(contiguous) || !empty(scatter) || !empty(ordinary))
        panic("NVIDIA low RAM diagnostic would retire live owner cookies");
    pmm::LowRamStats stats{};
    const bool consistent = pmm::diagnostic_low_ram();
    if (!ok || !consistent || !pmm::low_ram_stats(stats) || !stats.total_below) return 0;
    term::write(stats.free_above ? "[nvidia] real PMM free RAM at/above 4GiB present after low-RAM check\n" :
                                   "[nvidia] real PMM free RAM at/above 4GiB absent after low-RAM check\n");
    return stats.total_above ? 2 : 1;
}
