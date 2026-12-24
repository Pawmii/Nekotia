// The kernel's own page tables (see the address-space layout in neko/memory.hpp).
//
// vmm::init builds a fresh PML4:
//   * HHDM: every RAM range from the memory map, 2 MiB pages where possible, NX,
//     the framebuffer write-combining (PAT entry 4)
//   * the kernel image with per-section permissions (.text RX, .rodata R, data RW, NX)
// then enables EFER.NXE and CR0.WP and switches CR3. Limine's tables are not used afterwards.
#include "arch.hpp"

#include <neko/process.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>

extern "C" char __kernel_start[], __text_start[], __text_end[], __rodata_start[], __rodata_end[];
extern "C" char __data_start[], __data_end[], __symbols_start[], __symbols_end[];

namespace neko::vmm {
namespace {

constexpr uint64_t kPresent = 1ull << 0;
constexpr uint64_t kWritable = 1ull << 1;
constexpr uint64_t kUser = 1ull << 2;
constexpr uint64_t kWriteThrough = 1ull << 3;
constexpr uint64_t kCacheDisable = 1ull << 4;
constexpr uint64_t kHuge = 1ull << 7;     // PDE/PDPTE: large page
constexpr uint64_t kPat4K = 1ull << 7;    // PTE: PAT index bit
constexpr uint64_t kPat2M = 1ull << 12;   // PDE with kHuge: PAT index bit
constexpr uint64_t kGlobal = 1ull << 8;     // kernel pages: kept in the TLB across CR3 switches (CR4.PGE)
constexpr uint64_t kNoExecute = 1ull << 63;
constexpr uint64_t kForeign = 1ull << 9;    // available bit: the frame is not the address space's (PageFlags::Shared)
constexpr uint64_t kAddress = 0x000FFFFFFFFFF000ull;
constexpr uint64_t kPage = 0x1000;
constexpr uint64_t kLargePage = 0x200000;
constexpr uint64_t kKernelVirtualBase = 0xffffffff80000000ull;

constexpr uint64_t kHeapLimit = 64ull << 30;  // 64 GiB of address space for the heap
constexpr uint64_t kHeapChunk = 1ull << 20;   // grow by at least 1 MiB

uint64_t* g_pml4 = nullptr;
uint64_t g_hhdm = 0;
bool g_ready = false;
bool g_nx = false;
bool g_wc = false;
uint64_t g_table_pages = 0;
uint64_t g_heap_end = kHeapBase;
uint64_t g_stack_next = kStackBase;
uint64_t g_stack_guards[64];
uint32_t g_stack_count = 0;
uint64_t g_kernel_phys = 0;
sync::SpinLock g_vm_lock;  // recursive: the heap grower maps pages while holding it

bool has(PageFlags f, PageFlags bit) { return (f & bit) != PageFlags::None; }

uint64_t* table(uint64_t entry) { return static_cast<uint64_t*>(pmm::phys_to_virt(entry & kAddress)); }

uint64_t* root() { return g_pml4 ? g_pml4 : table(cpu::read_cr3()); }

// `soft`: return nullptr when out of memory instead of stopping (user address spaces).
uint64_t* new_table(bool soft = false) {
    void* p = pmm::alloc_page();
    if (!p) {
        if (soft) return nullptr;
        crash::fail(crash::StopCode::OutOfMemory, "vmm: no free page for a page table");
    }
    ++g_table_pages;
    return static_cast<uint64_t*>(p);
}

bool g_global = false;

// CR4.PGE, toggled off first: that drops every global entry the bootloader's tables left in the TLB.
void enable_global_pages() {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 13))) return;
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 & ~(1ull << 7)) : "memory");
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | (1ull << 7)) : "memory");
    g_global = true;
}

uint64_t leaf_flags(PageFlags f, bool large) {
    uint64_t v = kPresent;
    if (has(f, PageFlags::Write)) v |= kWritable;
    if (has(f, PageFlags::User)) v |= kUser;
    else v |= kGlobal;  // the kernel half is the same in every address space
    if (!has(f, PageFlags::Execute) && g_nx) v |= kNoExecute;
    if (has(f, PageFlags::Uncached)) v |= kCacheDisable | kWriteThrough;
    else if (has(f, PageFlags::WriteCombining) && g_wc) v |= large ? kPat2M : kPat4K;
    if (has(f, PageFlags::Shared) && !large) v |= kForeign;
    return v;
}

// Entry at `level` (3 = PML4 … 0 = PT) for `virt`; creates missing tables down to `level`.
// Returns nullptr when a large page already covers the address or `create` is false and a table is missing.
uint64_t* entry_in(uint64_t* t, uint64_t virt, int level, bool create, bool soft = false) {
    for (int l = 3; l > level; --l) {
        uint64_t& e = t[(virt >> (12 + 9 * l)) & 0x1FF];
        if (!(e & kPresent)) {
            if (!create) return nullptr;
            uint64_t* n = new_table(soft);
            if (!n) return nullptr;
            e = pmm::virt_to_phys(n) | kPresent | kWritable | kUser;  // permissions are decided by the leaf
            t = n;
            continue;
        }
        if (e & kHuge) return nullptr;
        t = table(e);
    }
    return &t[(virt >> (12 + 9 * level)) & 0x1FF];
}

uint64_t* entry(uint64_t virt, int level, bool create) { return entry_in(root(), virt, level, create); }

void invalidate(uint64_t virt) { __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory"); }

uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t(hi) << 32) | lo;
}

void wrmsr(uint32_t msr, uint64_t v) { __asm__ volatile("wrmsr" : : "c"(msr), "a"(uint32_t(v)), "d"(uint32_t(v >> 32))); }

void cpuid(uint32_t leaf, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
}

void enable_cpu_features() {
    uint32_t a, b, c, d;
    cpuid(0x80000000, a, b, c, d);
    if (a >= 0x80000001) {
        cpuid(0x80000001, a, b, c, d);
        if (d & (1u << 20)) {  // NX
            wrmsr(0xC0000080, rdmsr(0xC0000080) | (1ull << 11));
            g_nx = true;
        }
    }
    cpuid(1, a, b, c, d);
    if (d & (1u << 16)) {  // PAT: keep the reset layout but make entry 4 write-combining
        __asm__ volatile("wbinvd" ::: "memory");
        wrmsr(0x277, 0x0007040100070406ull);
        __asm__ volatile("wbinvd" ::: "memory");
        g_wc = true;
    }
}

void map_range_hhdm(uint64_t base, uint64_t length, bool framebuffer) {
    uint64_t start = base & ~(kPage - 1);
    uint64_t end = (base + length + kPage - 1) & ~(kPage - 1);
    PageFlags flags = PageFlags::Write | (framebuffer ? PageFlags::WriteCombining : PageFlags::None);
    for (uint64_t p = start; p < end;) {
        if ((p & (kLargePage - 1)) == 0 && p + kLargePage <= end) {
            if (uint64_t* pde = entry(g_hhdm + p, 1, true); pde && !(*pde & kPresent)) *pde = p | leaf_flags(flags, true) | kHuge;
            p += kLargePage;
        } else {
            if (uint64_t* pte = entry(g_hhdm + p, 0, true); pte && !(*pte & kPresent)) *pte = p | leaf_flags(flags, false);
            p += kPage;
        }
    }
}

void map_kernel_section(const char* from, const char* to, PageFlags flags) {
    uint64_t start = reinterpret_cast<uint64_t>(from) & ~(kPage - 1);
    uint64_t end = (reinterpret_cast<uint64_t>(to) + kPage - 1) & ~(kPage - 1);
    for (uint64_t v = start; v < end; v += kPage) {
        uint64_t* pte = entry(v, 0, true);
        *pte = (g_kernel_phys + (v - kKernelVirtualBase)) | leaf_flags(flags, false);
    }
}

}  // namespace

void init(uint64_t hhdm, uint64_t kernel_phys, const MemoryRange* ranges, size_t count) {
    g_hhdm = hhdm;
    g_kernel_phys = kernel_phys;
    enable_cpu_features();

    g_pml4 = new_table();
    for (size_t i = 0; i < count; ++i) map_range_hhdm(ranges[i].base, ranges[i].length, ranges[i].framebuffer);

    map_kernel_section(__kernel_start, __text_start, PageFlags::Write);  // Limine requests (written by the bootloader)
    map_kernel_section(__text_start, __text_end, PageFlags::Execute);
    map_kernel_section(__rodata_start, __rodata_end, PageFlags::None);
    map_kernel_section(__data_start, __data_end, PageFlags::Write);
    map_kernel_section(__symbols_start, __symbols_end, PageFlags::None);

    // Every top-level entry of the kernel half exists from now on, so user address spaces can
    // share it by copying PML4[256…511] once: later kernel mappings land in shared tables.
    for (int i = 256; i < 512; ++i)
        if (!(g_pml4[i] & kPresent)) g_pml4[i] = pmm::virt_to_phys(new_table()) | kPresent | kWritable;

    __asm__ volatile("mov %0, %%cr3" : : "r"(pmm::virt_to_phys(g_pml4)) : "memory");
    enable_global_pages();
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | (1ull << 16)) : "memory");  // WP: ring 0 honours read-only pages
    g_ready = true;
}

bool ready() { return g_ready; }

uint64_t root_phys() { return pmm::virt_to_phys(g_pml4); }

void load_on_this_cpu() {
    enable_cpu_features();  // NX and PAT are per-CPU MSRs
    __asm__ volatile("mov %0, %%cr3" : : "r"(root_phys()) : "memory");
    enable_global_pages();
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | (1ull << 16)) : "memory");
}

namespace {
// Temporary kernel mappings may span many page tables. The PDPT is shared by
// every address space, so keep it and reclaim only the empty PT and PD below it.
// Detach before invalidating, and return frames only after the TLB shootdown.
bool temporary(uint64_t virt) { return virt >= kFreeBase && virt < kStackBase; }

void invalidate_mapping(uint64_t virt) {
    uint64_t* retired[2];
    int count = 0;
    if (temporary(virt)) {
        for (int level = 1; level <= 2; ++level) {
            auto* parent = entry(virt, level, false);
            if (!parent || !(*parent & kPresent)) continue;
            if (*parent & kHuge) break;
            auto* child = table(*parent);
            size_t i = 0;
            while (i < 512 && !(child[i] & kPresent)) ++i;
            if (i != 512) break;
            *parent = 0;
            retired[count++] = child;
        }
    }
    invalidate(virt);
    smp::tlb_shootdown(virt);
    for (int i = 0; i < count; ++i) {
        pmm::free_page(retired[i]);
        --g_table_pages;
    }
}
} // namespace

bool map(uint64_t virt, uint64_t phys, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pte = entry_in(root(), virt & ~(kPage - 1), 0, true, temporary(virt));
    if (!pte) {
        if (temporary(virt)) invalidate_mapping(virt); // unwind a partially allocated path
        return false;
    }
    if (*pte & kPresent) return false;
    *pte = (phys & kAddress) | leaf_flags(flags, false);
    invalidate(virt);
    return true;
}

bool unmap(uint64_t virt) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pte = entry(virt, 0, false);
    if (!pte || !(*pte & kPresent)) return false;
    *pte = 0;
    invalidate_mapping(virt);
    return true;
}

bool protect(uint64_t virt, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pte = entry(virt, 0, false);
    if (!pte || !(*pte & kPresent)) return false;
    *pte = (*pte & kAddress) | leaf_flags(flags, false);
    invalidate(virt);
    smp::tlb_shootdown(virt);
    return true;
}

uint64_t translate(uint64_t virt) {
    sync::ScopedLock vm_guard(g_vm_lock); // serialize walks with page-table reclamation
    uint64_t* t = root();
    for (int l = 3; l >= 0; --l) {
        uint64_t e = t[(virt >> (12 + 9 * l)) & 0x1FF];
        if (!(e & kPresent)) return ~0ull;
        if (l == 0) return (e & kAddress) | (virt & 0xFFF);
        if ((e & kHuge) && (l == 1 || l == 2)) {
            uint64_t size = 1ull << (12 + 9 * l);
            return (e & kAddress & ~(size - 1)) | (virt & (size - 1));
        }
        t = table(e);
    }
    return ~0ull;
}

bool map_fresh(uint64_t virt, size_t size, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t pages = (size + kPage - 1) / kPage;
    for (uint64_t i = 0; i < pages; ++i) {
        void* frame = pmm::alloc_page();
        if (!frame || !map(virt + i * kPage, pmm::virt_to_phys(frame), flags)) {
            if (frame) pmm::free_page(frame);
            for (uint64_t j = 0; j < i; ++j) {  // roll back
                uint64_t v = virt + j * kPage;
                uint64_t phys = translate(v);
                unmap(v);
                pmm::free_page(pmm::phys_to_virt(phys));
            }
            return false;
        }
    }
    return true;
}

void* map_mmio(uint64_t phys, size_t size) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t first = phys & ~(kPage - 1);
    uint64_t last = (phys + size + kPage - 1) & ~(kPage - 1);
    for (uint64_t p = first; p < last; p += kPage) {
        uint64_t* pte = entry(g_hhdm + p, 0, true);
        if (!pte || (*pte & kPresent)) continue;  // already reachable (RAM in the HHDM, or mapped earlier)
        *pte = p | leaf_flags(PageFlags::Write | PageFlags::Uncached, false);
        invalidate(g_hhdm + p);
    }
    return reinterpret_cast<void*>(g_hhdm + phys);
}

namespace {
constexpr uint64_t kMaxProbeBytes = 16 * kPage;

bool probe_range(uint64_t virt, uint64_t phys, uint64_t bytes) {
    // Check arithmetic and HHDM bounds before forming any virtual addresses.
    return g_ready && g_nx && g_hhdm < kHeapBase && phys &&
           !(virt & (kPage - 1)) && !(phys & (kPage - 1)) && !(bytes & (kPage - 1)) &&
           bytes && bytes <= kMaxProbeBytes && virt >= kIoProbeBase &&
           virt < kIoProbeEnd && bytes <= kIoProbeEnd - virt &&
           phys <= kAddress && bytes - 1 <= (kAddress | (kPage - 1)) - phys &&
           phys < kHeapBase - g_hhdm && bytes <= kHeapBase - g_hhdm - phys;
}

bool probe_leaf(uint64_t virt, uint64_t phys) {
    auto* pte = entry(virt, 0, false);
    // The current CR3 (including a userspace process invoking a signed driver)
    // must see the same shared high-half PDPT initialized before space creation.
    auto* active = table(cpu::read_cr3());
    uint32_t slot = (virt >> 39) & 0x1FFu;
    uint64_t top = root()[slot];
    if ((top & (kPresent | kUser)) != kPresent ||
        (active[slot] & (kAddress | kPresent | kUser)) != (top & (kAddress | kPresent | kUser)))
        return false;
    constexpr uint64_t fields = kAddress | kPresent | kWritable | kUser | kNoExecute |
                                kPat4K | kWriteThrough | kCacheDisable;
    // PAT index 3 (PCD=PWT=1, PAT=0) is UC in the programmed PAT and reset layout.
    constexpr uint64_t required = kPresent | kNoExecute | kWriteThrough | kCacheDisable;
    return pte && (*pte & fields) == (phys | required);
}

bool remove_probe_pages(uint64_t virt, uint64_t bytes) {
    uint64_t* retired[2 * kMaxProbeBytes / kPage];
    size_t count = 0;
    for (uint64_t off = 0; off < bytes; off += kPage) {
        auto* pte = entry(virt + off, 0, false);
        if (pte && (*pte & kPresent)) *pte = 0;
    }
    // Detach empty PT/PD before flushing remote paging-structure caches. The
    // PDPT itself is shared across CR3s and must always be kept.
    for (uint64_t off = 0; off < bytes; off += kPage) {
        for (int level = 1; level <= 2; ++level) {
            auto* parent = entry(virt + off, level, false);
            if (!parent || !(*parent & kPresent)) continue;
            if (*parent & kHuge) break;
            auto* child = table(*parent);
            size_t i = 0;
            while (i < 512 && !(child[i] & kPresent)) ++i;
            if (i != 512) break;
            *parent = 0;
            retired[count++] = child;
        }
    }
    smp::tlb_flush_local(virt, bytes / kPage);
    if (!smp::tlb_shootdown_range_checked(virt, bytes / kPage))
        return false; // retain detached page-table frames permanently
    for (size_t i = 0; i < count; ++i) {
        pmm::free_page(retired[i]);
        --g_table_pages;
    }
    return true;
}
} // namespace

bool map_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes) {
    sync::ScopedLock guard(g_vm_lock);
    if (!probe_range(virt, phys, bytes)) return false;
    // Reject *all* existing HHDM aliases, including 2 MiB RAM mappings and
    // write-combining firmware framebuffer mappings. Never change their types.
    for (uint64_t off = 0; off < bytes; off += kPage)
        if (translate(virt + off) != ~0ull || translate(g_hhdm + phys + off) != ~0ull) return false;
    for (uint64_t off = 0; off < bytes; off += kPage) {
        auto* pte = entry_in(root(), virt + off, 0, true, true);
        if (!pte) {
            // No alias has been published. Detach and reclaim only after a
            // verified TLB flush; a failed flush quarantines these tables.
            remove_probe_pages(virt, bytes);
            return false;
        }
        *pte = (phys + off) | leaf_flags(PageFlags::Uncached, false);
        invalidate(virt + off);
    }
    return true;
}

bool is_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes) {
    sync::ScopedLock guard(g_vm_lock);
    if (!probe_range(virt, phys, bytes)) return false;
    for (uint64_t off = 0; off < bytes; off += kPage)
        if (!probe_leaf(virt + off, phys + off)) return false;
    return true;
}

bool unmap_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes) {
    sync::ScopedLock guard(g_vm_lock);
    if (!is_io_probe_ro(virt, phys, bytes)) return false;
    return remove_probe_pages(virt, bytes);
}

bool grow_heap(size_t min_bytes) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t chunk = (min_bytes > kHeapChunk ? min_bytes : kHeapChunk);
    chunk = (chunk + kPage - 1) & ~(kPage - 1);
    if (g_heap_end + chunk > kHeapBase + kHeapLimit) return false;
    if (!map_fresh(g_heap_end, chunk, PageFlags::Write)) return false;
    heap::add_region(reinterpret_cast<void*>(g_heap_end), chunk);
    g_heap_end += chunk;
    return true;
}

uint64_t create_stack(size_t size) {
    sync::ScopedLock vm_guard(g_vm_lock);
    size = (size + kPage - 1) & ~(kPage - 1);
    if (g_stack_count == 64) return 0;
    uint64_t guard = g_stack_next;
    uint64_t bottom = guard + kPage;  // the guard page itself is never mapped
    if (!map_fresh(bottom, size, PageFlags::Write)) return 0;
    g_stack_guards[g_stack_count++] = guard;
    g_stack_next = bottom + size;
    return bottom + size;
}

bool is_stack_guard(uint64_t address) {
    for (uint32_t i = 0; i < g_stack_count; ++i)
        if (address >= g_stack_guards[i] && address < g_stack_guards[i] + kPage) return true;
    return false;
}

// ---------------------------------------------------------------- user address spaces

uint64_t* space_create() {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pml4 = new_table(true);
    if (!pml4) return nullptr;
    for (int i = 256; i < 512; ++i) pml4[i] = g_pml4[i];
    return pml4;
}

void space_destroy(uint64_t* pml4) {
    if (!pml4 || pml4 == g_pml4) return;
    sync::ScopedLock vm_guard(g_vm_lock);
    for (int i = 0; i < 256; ++i) {  // the lower half only: the upper half belongs to the kernel
        if (!(pml4[i] & kPresent)) continue;
        uint64_t* pdpt = table(pml4[i]);
        for (int j = 0; j < 512; ++j) {
            if (!(pdpt[j] & kPresent)) continue;
            uint64_t* pd = table(pdpt[j]);
            for (int k = 0; k < 512; ++k) {
                if (!(pd[k] & kPresent)) continue;
                uint64_t* pt = table(pd[k]);
                for (int l = 0; l < 512; ++l)
                    if ((pt[l] & kPresent) && !(pt[l] & kForeign)) pmm::free_page(pmm::phys_to_virt(pt[l] & kAddress));
                pmm::free_page(pt);
                --g_table_pages;
            }
            pmm::free_page(pd);
            --g_table_pages;
        }
        pmm::free_page(pdpt);
        --g_table_pages;
    }
    pmm::free_page(pml4);
    --g_table_pages;
}

int64_t space_copy(uint64_t* from, uint64_t* to) {
    if (!from || !to) return -1;
    int64_t copied = 0;
    for (int i = 0; i < 256; ++i) {
        if (!(from[i] & kPresent)) continue;
        uint64_t* pdpt = table(from[i]);
        for (int j = 0; j < 512; ++j) {
            if (!(pdpt[j] & kPresent)) continue;
            uint64_t* pd = table(pdpt[j]);
            for (int k = 0; k < 512; ++k) {
                if (!(pd[k] & kPresent)) continue;
                uint64_t* pt = table(pd[k]);
                for (int l = 0; l < 512; ++l) {
                    uint64_t e = pt[l];
                    if (!(e & kPresent)) continue;
                    uint64_t virt = (uint64_t(i) << 39) | (uint64_t(j) << 30) | (uint64_t(k) << 21) | (uint64_t(l) << 12);
                    uint64_t phys = e & kAddress;
                    if (!(e & kForeign)) {  // its own page: a private copy
                        void* page = pmm::alloc_page();
                        if (!page) return -1;
                        mem::copy(page, pmm::phys_to_virt(phys), kPage);
                        phys = pmm::virt_to_phys(page);
                        ++copied;
                    }
                    sync::ScopedLock vm_guard(g_vm_lock);
                    uint64_t* dst = entry_in(to, virt, 0, true, true);
                    if (!dst) {
                        if (!(e & kForeign)) pmm::free_page(pmm::phys_to_virt(phys));
                        return -1;
                    }
                    *dst = phys | (e & ~kAddress);
                }
            }
        }
    }
    return copied;
}

bool space_map(uint64_t* pml4, uint64_t virt, uint64_t phys, PageFlags flags) {
    if (virt >= 0x0000800000000000ull) return false;
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, true, true);
    if (!pte || (*pte & kPresent)) return false;
    *pte = (phys & kAddress) | leaf_flags(flags | PageFlags::User, false);
    return true;
}

uint64_t space_unmap(uint64_t* pml4, uint64_t virt) {
    if (virt >= 0x0000800000000000ull) return ~0ull;
    uint64_t phys;
    {
        sync::ScopedLock vm_guard(g_vm_lock);
        uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, false);
        if (!pte || !(*pte & kPresent)) return ~0ull;
        phys = *pte & kAddress;
        *pte = 0;
    }
    invalidate(virt);
    smp::tlb_shootdown(virt);  // other threads of the program may run on other CPUs
    return phys;
}

uint64_t space_unmap_range(uint64_t* pml4, uint64_t virt, uint64_t pages, void (*each)(uint64_t, void*), void* ctx) {
    if (virt >= 0x0000800000000000ull || pages == 0) return 0;
    if (pages > (0x0000800000000000ull - virt) / kPage) pages = (0x0000800000000000ull - virt) / kPage;
    // Clear the entries in chunks (the lock is held for a bounded time), remembering the frames.
    constexpr uint64_t kChunk = 256;
    uint64_t frames[kChunk];
    uint64_t mapped = 0;
    for (uint64_t done = 0; done < pages;) {
        uint64_t n = pages - done < kChunk ? pages - done : kChunk;
        {
            sync::ScopedLock vm_guard(g_vm_lock);
            for (uint64_t i = 0; i < n; ++i) {
                uint64_t* pte = entry_in(pml4, virt + (done + i) * kPage, 0, false);
                if (!pte || !(*pte & kPresent)) {
                    frames[i] = ~0ull;
                    continue;
                }
                frames[i] = (*pte & kAddress) | ((*pte & kForeign) ? 1 : 0);
                *pte = 0;
            }
        }
        uint64_t start = virt + done * kPage;
        smp::tlb_flush_local(start, n);
        smp::tlb_shootdown_range(start, n);  // before anyone may reuse the frames
        for (uint64_t i = 0; i < n; ++i) {
            if (frames[i] == ~0ull) continue;
            ++mapped;
            if (each) each(frames[i], ctx);
        }
        done += n;
    }
    return mapped;
}

bool space_protect(uint64_t* pml4, uint64_t virt, PageFlags flags) {
    {
        sync::ScopedLock vm_guard(g_vm_lock);
        uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, false);
        // Shared pages keep the rights they were mapped with (a read-only mapping must not become writable).
        if (!pte || !(*pte & kPresent) || !(*pte & kUser) || (*pte & kForeign)) return false;
        *pte = (*pte & kAddress) | leaf_flags(flags | PageFlags::User, false);
    }
    invalidate(virt);
    smp::tlb_shootdown(virt);
    return true;
}

void space_add_flags(uint64_t* pml4, uint64_t virt, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, false);
    if (!pte || !(*pte & kPresent)) return;
    if (has(flags, PageFlags::Write)) *pte |= kWritable;
    if (has(flags, PageFlags::Execute)) *pte &= ~kNoExecute;
}

uint64_t space_translate(uint64_t* pml4, uint64_t virt) {
    uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, false);
    if (!pte || !(*pte & kPresent)) return ~0ull;
    return (*pte & kAddress) | (virt & (kPage - 1));
}

bool space_check(uint64_t* pml4, uint64_t virt, uint64_t length, bool write) {
    if (!pml4) return false;
    if (length == 0) return virt < 0x0000800000000000ull;
    uint64_t end = virt + length;
    if (end < virt || end > 0x0000800000000000ull) return false;
    for (uint64_t page = virt & ~(kPage - 1); page < end; page += kPage) {
        uint64_t* pte = entry_in(pml4, page, 0, false);
        if (!pte) return false;
        uint64_t e = *pte;
        if (!(e & kPresent) || !(e & kUser) || (write && !(e & kWritable))) return false;
    }
    return true;
}

Stats stats() {
    Stats s{};
    s.table_pages = g_table_pages;
    s.heap_mapped = g_heap_end - kHeapBase;
    s.stacks = g_stack_count;
    s.kernel_phys = g_kernel_phys;
    s.text_bytes = uint64_t(__text_end - __text_start);
    s.rodata_bytes = uint64_t(__rodata_end - __rodata_start);
    s.data_bytes = uint64_t(__data_end - __data_start);
    s.nx = g_nx;
    s.write_combining = g_wc;
    s.global_pages = g_global;
    return s;
}

}  // namespace neko::vmm
