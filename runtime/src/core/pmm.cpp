// Buddy allocator for physical memory.
//
// Every usable RAM region becomes a zone. A zone keeps one metadata byte per
// frame (carved from the start of the region): kFreeHead | order for the first
// frame of a free block; a private user order-0 frame has its own owner/pin
// state; 0 otherwise. Free blocks of each order are kept in a
// doubly linked list stored inside the blocks themselves (through the HHDM).
//
// One spin lock guards the lists and the metadata: every CPU allocates and frees (process exit on
// one CPU while another maps pages for its program). Zeroing happens outside it.
//
// Blocks are aligned to their size in *physical* addresses (buddy of frame n at
// order k is n ^ 2^k), so alloc_order(4) gives 64 KiB that is also 64 KiB aligned —
// what DMA engines want.
#include <neko/runtime.hpp>
#include <neko/user_pin.hpp>
#include <neko/firmware_boot.hpp>
#include "user_pin_internal.hpp"

namespace neko::pmm {
namespace {

constexpr uint8_t kFreeHead = 0x80;
// Private user order-0 frames have explicit mapping ownership. The lower
// nibble counts independent leases (bounded at 15 per frame). No ordinary
// kernel/DMA/compound frame can be pinned through this tag.
constexpr uint8_t kUserPage = 0x40;
constexpr uint8_t kUserMapped = 0x20;
constexpr uint8_t kUserRetired = 0x10;
constexpr uint8_t kUserPinMask = 0x0f;
static_assert(kUserPinMask == user_pin::kMaxPinsPerPage);
constexpr uint32_t kMaxZones = 64;

struct FreeBlock {
    FreeBlock* next;
    FreeBlock* prev;
    // A second intrusive index of actual free blocks wholly below 4GiB.
    // It never changes ordinary global order/LIFO selection.
    FreeBlock* low_next;
    FreeBlock* low_prev;
    uint64_t audit_epoch; // integration witness only, not allocation state
};
static_assert(sizeof(FreeBlock) <= kPageSize);
constexpr uint64_t kLowPfn = kLowRamLimit / kPageSize;
static_assert((kLowPfn & ((1ull << kMaxOrder) - 1)) == 0);
bool below_4g(uint64_t pfn, uint32_t order) {
    if (order > kMaxOrder) return false;
    const uint64_t frames = 1ull << order;
    return !(pfn & (frames - 1)) && pfn < kLowPfn && frames <= kLowPfn - pfn;
}

struct Zone {
    uint64_t first_pfn;  // physical frame number of meta[0]
    uint64_t pages;
    uint8_t* meta;
};

Zone g_zones[kMaxZones];
uint32_t g_zone_count = 0;
FreeBlock* g_free[kMaxOrder + 1];
uint64_t g_free_blocks[kMaxOrder + 1];
FreeBlock* g_low_free[kMaxOrder + 1];
uint64_t g_low_free_blocks[kMaxOrder + 1];
uint64_t g_free_pages = 0;
uint64_t g_total_pages = 0;
uint64_t g_low_free_pages = 0;
uint64_t g_low_total_pages = 0;
uint64_t g_low_audit_epoch = 0;
uint64_t g_hhdm = 0;
sync::SpinLock g_lock;

uint64_t pfn_of(const void* virt) { return virt_to_phys(virt) / kPageSize; }
FreeBlock* block_at(uint64_t pfn) { return static_cast<FreeBlock*>(phys_to_virt(pfn * kPageSize)); }

Zone* zone_of(uint64_t pfn) {
    for (uint32_t i = 0; i < g_zone_count; ++i)
        if (pfn >= g_zones[i].first_pfn && pfn < g_zones[i].first_pfn + g_zones[i].pages) return &g_zones[i];
    return nullptr;
}

void push(Zone& z, uint64_t pfn, uint32_t order) {
    FreeBlock* b = block_at(pfn);
    b->prev = nullptr;
    b->next = g_free[order];
    if (b->next) b->next->prev = b;
    g_free[order] = b;
    b->low_next = b->low_prev = nullptr;
    b->audit_epoch = 0;
    // Every global insertion has the same exact full-block membership
    // classification, including initial zone coverage, split and coalesce.
    if (below_4g(pfn, order)) {
        b->low_next = g_low_free[order];
        if (b->low_next) b->low_next->low_prev = b;
        g_low_free[order] = b;
        ++g_low_free_blocks[order];
        g_low_free_pages += 1ull << order;
    }
    z.meta[pfn - z.first_pfn] = uint8_t(kFreeHead | order);
    ++g_free_blocks[order];
    g_free_pages += 1ull << order;
}

void unlink(Zone& z, uint64_t pfn, uint32_t order) {
    FreeBlock* b = block_at(pfn);
    // Remove the low index entry before the free page becomes allocated or
    // a differently sized buddy. Membership uses immutable PFN/order.
    if (below_4g(pfn, order)) {
        if ((!b->low_prev && g_low_free[order] != b) || !g_low_free_blocks[order] ||
            g_low_free_pages < (1ull << order))
            crash::fail(crash::StopCode::HeapCorruption, "pmm: missing low RAM index member");
        if (b->low_prev) b->low_prev->low_next = b->low_next;
        else g_low_free[order] = b->low_next;
        if (b->low_next) b->low_next->low_prev = b->low_prev;
        --g_low_free_blocks[order];
        g_low_free_pages -= 1ull << order;
    } else if (b->low_next || b->low_prev) {
        crash::fail(crash::StopCode::HeapCorruption, "pmm: high RAM in low index");
    }
    if (b->prev) b->prev->next = b->next;
    else g_free[order] = b->next;
    if (b->next) b->next->prev = b->prev;
    z.meta[pfn - z.first_pfn] = 0;
    --g_free_blocks[order];
    g_free_pages -= 1ull << order;
}

void release(uint64_t pfn, uint32_t order) {
    Zone* z = zone_of(pfn);
    if (!z || order > kMaxOrder || (pfn & ((1ull << order) - 1)) != 0)
        crash::fail(crash::StopCode::HeapCorruption, "pmm: free of a block that was never allocated here");
    // Already free: the head of a free block, or inside a bigger one (any aligned head covering pfn).
    for (uint32_t k = 0; k <= kMaxOrder; ++k) {
        uint64_t head = pfn & ~((1ull << k) - 1);
        if (head < z->first_pfn) break;
        uint8_t m = z->meta[head - z->first_pfn];
        if ((m & kFreeHead) && (m & 0x7F) >= k)
            crash::fail(crash::StopCode::HeapCorruption, "pmm: double free of a page");
    }

    while (order < kMaxOrder) {
        uint64_t buddy = pfn ^ (1ull << order);
        if (buddy < z->first_pfn || buddy + (1ull << order) > z->first_pfn + z->pages) break;
        if (z->meta[buddy - z->first_pfn] != uint8_t(kFreeHead | order)) break;
        unlink(*z, buddy, order);
        pfn &= ~(1ull << order);
        ++order;
    }
    push(*z, pfn, order);
}

uint32_t order_for(uint64_t pages) {
    uint32_t order = 0;
    while ((1ull << order) < pages) ++order;
    return order;
}

}  // namespace

void init(uint64_t hhdm_offset) { g_hhdm = hhdm_offset; }

void add_region(void* virt_base, size_t size) {
    sync::ScopedLock guard(g_lock);
    if (g_zone_count == kMaxZones) return;
    uint64_t start = mem::align_up(virt_to_phys(virt_base), kPageSize) / kPageSize;
    uint64_t end = mem::align_down(virt_to_phys(virt_base) + size, kPageSize) / kPageSize;
    if (end <= start + 1) return;

    // Metadata: one byte per frame, stored in the first frames of the region.
    uint64_t frames = end - start;
    uint64_t meta_frames = (frames + kPageSize - 1) / kPageSize;
    if (meta_frames >= frames) return;

    Zone& z = g_zones[g_zone_count++];
    z.meta = static_cast<uint8_t*>(phys_to_virt(start * kPageSize));
    z.first_pfn = start + meta_frames;
    z.pages = frames - meta_frames;
    mem::set(z.meta, 0, z.pages);
    g_total_pages += z.pages;
    // Count actual usable RAM after the zone's metadata reservation, not
    // a presumed low-memory machine or a device aperture.
    if (z.first_pfn < kLowPfn) {
        const uint64_t below = kLowPfn - z.first_pfn;
        g_low_total_pages += z.pages < below ? z.pages : below;
    }

    // Cover the zone with the largest naturally aligned blocks.
    uint64_t pfn = z.first_pfn, last = z.first_pfn + z.pages;
    while (pfn < last) {
        uint32_t order = kMaxOrder;
        while (order > 0 && ((pfn & ((1ull << order) - 1)) != 0 || pfn + (1ull << order) > last)) --order;
        push(z, pfn, order);
        pfn += 1ull << order;
    }
}

namespace {
void* allocate_order(uint32_t order, bool private_user, bool low_only = false) {
    if (order > kMaxOrder || (private_user && (order || low_only))) return nullptr;
    uint64_t pfn;
    {
        sync::ScopedLock guard(g_lock);
        // Ordinary allocation still takes exactly the old global list
        // head. Low requests select only the low index, in O(kMaxOrder)
        // even with arbitrarily many fragmented higher physical frames.
        auto** heads = low_only ? g_low_free : g_free;
        uint32_t o = order;
        while (o <= kMaxOrder && !heads[o]) ++o;
        if (o > kMaxOrder) return nullptr; // never fall back above 4GiB
        pfn = pfn_of(heads[o]);
        if (low_only && !below_4g(pfn, o))
            crash::fail(crash::StopCode::HeapCorruption, "pmm: invalid low RAM allocation head");
        Zone* z = zone_of(pfn);
        unlink(*z, pfn, o);
        while (o > order) {  // split, keep the lower half, free the upper one
            --o;
            push(*z, pfn + (1ull << o), o);
        }
        if (private_user) z->meta[pfn - z->first_pfn] = kUserPage;
    }
    void* p = phys_to_virt(pfn * kPageSize);
    mem::set(p, 0, kPageSize << order);
    return p;
}

// Integration-only exact membership audit of the actual native lists.
// Epoch witness marks each currently global+low free head, then consumes
// it exactly once walking the low index. No synthetic RAM/list insertion.
// Invariant failure cannot affect allocation eligibility: audit_epoch is
// never read by the allocator or exposed in allocated (zeroed) frames.
bool valid_head(FreeBlock* b, uint32_t order, uint64_t& pfn) {
    if (!b || (reinterpret_cast<uint64_t>(b) & (kPageSize - 1))) return false;
    pfn = pfn_of(b);
    auto* z = zone_of(pfn);
    const uint64_t frames = 1ull << order;
    return z && block_at(pfn) == b && !(pfn & (frames - 1)) &&
           frames <= z->first_pfn + z->pages - pfn &&
           z->meta[pfn - z->first_pfn] == uint8_t(kFreeHead | order);
}
bool audit_low_index_locked() {
    if (g_low_audit_epoch == ~uint64_t(0)) return false;
    const uint64_t epoch = ++g_low_audit_epoch;
    uint64_t budget = 262144; // bounded integration-only free-head visits
    uint64_t free_all = 0, free_low = 0, total_all = 0, total_low = 0;
    for (uint32_t i = 0; i < g_zone_count; ++i) {
        const auto& z = g_zones[i];
        total_all += z.pages;
        if (z.first_pfn < kLowPfn) {
            const uint64_t below = kLowPfn - z.first_pfn;
            total_low += z.pages < below ? z.pages : below;
        }
    }
    for (uint32_t o = 0; o <= kMaxOrder; ++o) {
        uint64_t global_count = 0, expected_low = 0, actual_low = 0;
        FreeBlock* prev = nullptr;
        for (auto* b = g_free[o]; b; b = b->next) {
            uint64_t pfn = 0;
            if (!budget || ++global_count > g_free_blocks[o] || !valid_head(b, o, pfn) || b->prev != prev)
                return false;
            --budget;
            if (below_4g(pfn, o)) { b->audit_epoch = epoch; ++expected_low; }
            else if (b->low_next || b->low_prev) return false;
            prev = b;
        }
        if (global_count != g_free_blocks[o] || expected_low != g_low_free_blocks[o]) return false;
        prev = nullptr;
        for (auto* b = g_low_free[o]; b; b = b->low_next) {
            uint64_t pfn = 0;
            if (!budget || ++actual_low > expected_low || !valid_head(b, o, pfn) ||
                !below_4g(pfn, o) || b->low_prev != prev || b->audit_epoch != epoch) return false;
            --budget;
            b->audit_epoch = 0; // reject repeat/extra members of the low index
            prev = b;
        }
        if (actual_low != expected_low) return false;
        free_all += global_count * (1ull << o);
        free_low += actual_low * (1ull << o);
    }
    return free_all == g_free_pages && free_low == g_low_free_pages &&
           total_all == g_total_pages && total_low == g_low_total_pages &&
           free_low <= total_low && free_low <= free_all && total_low <= total_all &&
           free_all - free_low <= total_all - total_low;
}

// Callers hold g_lock. The address is derived from a validated private PTE,
// not a user supplied physical address or HHDM pointer.
uint8_t* user_entry(uint64_t physical) {
    if (!physical || (physical & (kPageSize - 1))) return nullptr;
    uint64_t pfn = physical / kPageSize;
    auto* zone = zone_of(pfn);
    if (!zone) return nullptr;
    auto* entry = &zone->meta[pfn - zone->first_pfn];
    return (*entry & (kFreeHead | kUserPage)) == kUserPage ? entry : nullptr;
}
} // namespace

void* alloc_order(uint32_t order) { return allocate_order(order, false); }
void* alloc_order_below_4g(uint32_t order) { return allocate_order(order, false, true); }

bool low_ram_stats(LowRamStats& out) {
    sync::ScopedLock guard(g_lock);
    if (g_low_total_pages > g_total_pages || g_low_free_pages > g_free_pages ||
        g_low_free_pages > g_low_total_pages || g_free_pages - g_low_free_pages > g_total_pages - g_low_total_pages)
        return false;
    out = {g_low_total_pages, g_low_free_pages, g_total_pages - g_low_total_pages,
           g_free_pages - g_low_free_pages};
    return true;
}

bool diagnostic_low_ram() {
    if (!sysinfo::integration_test_requested()) return false;
    // Pure boundary geometry (not synthetic physical allocation).
    if (!below_4g(kLowPfn - 1, 0) || below_4g(kLowPfn, 0) ||
        !below_4g(kLowPfn - 4, 2) || below_4g(kLowPfn - 2, 2) ||
        below_4g(~uint64_t(0), 0) || below_4g(0, kMaxOrder + 1) ||
        alloc_order_below_4g(kMaxOrder + 1)) return false;
    {
        sync::ScopedLock guard(g_lock);
        if (!audit_low_index_locked()) return false;
    }
    auto* small = static_cast<uint8_t*>(alloc_order_below_4g(0));
    auto* whole = static_cast<uint8_t*>(alloc_order_below_4g(2));
    auto* any = static_cast<uint8_t*>(alloc_order(0));
    bool ok = small && whole && any;
    if (ok) {
        const uint64_t sp = virt_to_phys(small), wp = virt_to_phys(whole), ap = virt_to_phys(any);
        ok = below_4g(sp / kPageSize, 0) && below_4g(wp / kPageSize, 2) &&
             !(sp & (kPageSize - 1)) && !(wp & (4 * kPageSize - 1)) &&
             sp != ap && (sp < wp || sp - wp >= 4 * kPageSize) &&
             (ap < wp || ap - wp >= 4 * kPageSize);
        for (size_t i = 0; ok && i < kPageSize; ++i) ok = small[i] == 0 && any[i] == 0;
        for (size_t i = 0; ok && i < 4 * kPageSize; ++i) ok = whole[i] == 0;
        if (ok) {
            small[0] = 0x5a; whole[4 * kPageSize - 1] = 0xa5; any[0] = 0x69;
            ok = small[0] == 0x5a && whole[4 * kPageSize - 1] == 0xa5 && any[0] == 0x69;
        }
    }
    free_order(any, 0); free_order(whole, 2); free_order(small, 0);
    sync::ScopedLock guard(g_lock);
    const bool consistent = audit_low_index_locked();
    return ok && consistent;
}

namespace user_backing {
void* allocate() { return allocate_order(0, true); }

bool adopt(uint64_t physical) {
    sync::ScopedLock guard(g_lock);
    auto* entry = user_entry(physical);
    if (!entry || *entry != kUserPage) return false;
    *entry = kUserPage | kUserMapped;
    return true;
}

bool tagged(uint64_t physical) {
    sync::ScopedLock guard(g_lock);
    return user_entry(physical) != nullptr;
}

bool mapped(uint64_t physical) {
    sync::ScopedLock guard(g_lock);
    auto* entry = user_entry(physical);
    return entry && (*entry & (kUserMapped | kUserRetired)) == kUserMapped;
}

bool retain(uint64_t physical) {
    sync::ScopedLock guard(g_lock);
    auto* entry = user_entry(physical);
    if (!entry || (*entry & (kUserMapped | kUserRetired)) != kUserMapped ||
        (*entry & kUserPinMask) == kUserPinMask)
        return false;
    ++*entry;
    return true;
}

bool put(uint64_t physical, bool& returned) {
    returned = false;
    sync::ScopedLock guard(g_lock);
    auto* entry = user_entry(physical);
    if (!entry || !(*entry & kUserPinMask)) return false;
    uint8_t state = *entry & (kUserMapped | kUserRetired);
    if (state != kUserMapped && state != kUserRetired) return false;
    --*entry;
    if (*entry == (kUserPage | kUserRetired)) {
        *entry = 0; // clear even if coalescing moves the free head elsewhere
        release(physical / kPageSize, 0);
        returned = true;
    }
    return true;
}
} // namespace user_backing

void free_order(void* block, uint32_t order) {
    if (!block) return;
    if ((reinterpret_cast<uintptr_t>(block) & (kPageSize - 1)) != 0)
        crash::fail(crash::StopCode::HeapCorruption, "pmm: free of an unaligned address");
    sync::ScopedLock guard(g_lock);
    const uint64_t pfn = pfn_of(block);
    auto* zone = zone_of(pfn);
    if (zone && order <= kMaxOrder) {
        const uint64_t n = 1ull << order;
        if (n > zone->first_pfn + zone->pages - pfn)
            crash::fail(crash::StopCode::HeapCorruption, "pmm: free crosses a zone");
        if (!order) {
            uint8_t& entry = zone->meta[pfn - zone->first_pfn];
            if ((entry & (kFreeHead | kUserPage)) == kUserPage) {
                if (entry & kUserRetired)
                    crash::fail(crash::StopCode::HeapCorruption, "pmm: duplicate private user owner drop");
                if (entry & kUserPinMask) {
                    if (!(entry & kUserMapped))
                        crash::fail(crash::StopCode::HeapCorruption, "pmm: pin without private mapping owner");
                    entry = kUserPage | kUserRetired | (entry & kUserPinMask);
                    return; // lease(s), not this mapping, now own the backing
                }
                entry = 0;
            }
        } else {
            for (uint64_t i = 0; i < n; ++i)
                if ((zone->meta[pfn - zone->first_pfn + i] & (kFreeHead | kUserPage)) == kUserPage)
                    crash::fail(crash::StopCode::HeapCorruption, "pmm: compound free of private user backing");
        }
    }
    release(pfn, order);
}

void* alloc_page() { return alloc_order(0); }
void free_page(void* page) { free_order(page, 0); }
void* alloc_contiguous(uint64_t pages) { return pages ? alloc_order(order_for(pages)) : nullptr; }
void free_contiguous(void* block, uint64_t pages) { free_order(block, order_for(pages)); }

uint64_t free_pages() { return g_free_pages; }
uint64_t total_pages() { return g_total_pages; }
uint64_t free_blocks(uint32_t order) { return order <= kMaxOrder ? g_free_blocks[order] : 0; }

uint32_t largest_free_order() {
    sync::ScopedLock guard(g_lock);
    for (uint32_t o = kMaxOrder + 1; o-- > 0;)
        if (g_free[o]) return o;
    return ~0u;
}

uint64_t virt_to_phys(const void* virt) { return reinterpret_cast<uint64_t>(virt) - g_hhdm; }
void* phys_to_virt(uint64_t phys) { return reinterpret_cast<void*>(phys + g_hhdm); }

}  // namespace neko::pmm
