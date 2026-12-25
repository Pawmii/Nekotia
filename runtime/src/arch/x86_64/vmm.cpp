// The kernel's own page tables (see the address-space layout in neko/memory.hpp).
//
// vmm::init builds a fresh PML4:
//   * HHDM: every RAM range from the memory map, 2 MiB pages where possible, NX,
//     the framebuffer write-combining (PAT entry 4)
//   * the kernel image with per-section permissions (.text RX, .rodata R, data RW, NX)
// then enables EFER.NXE and CR0.WP and switches CR3. Limine's tables are not used afterwards.
#include "arch.hpp"
#include "device_mmio_internal.hpp"
#include "module_image_internal.hpp"

#include <neko/process.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>
#include <neko/user_pin.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/vfs.hpp>
#include "../../core/user_pin_internal.hpp"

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

// Fixed authenticated module catalogue. The exact span includes the guard
// before the first image, every inter-image guard, and the final guard.
// All changes and ordinary-API exclusion serialize with g_vm_lock.
constexpr uint64_t kModuleBase = 0xffffffffa0000000ull;
constexpr uint64_t kModuleLimit = 0xffffffffc0000000ull; // same kernel PD
constexpr uint32_t kModuleSlots = 64;
constexpr uint32_t kModuleTables = 257; // preceding 2MiB + at most 512MiB
constexpr uint64_t kAccessed = 1ull << 5;
constexpr uint64_t kLeafMutable = kAccessed | (1ull << 6);
enum class ImagePhase : uint8_t { Cold, Early, Between, Runtime };
enum class ImageState : uint8_t { Idle, Allocating, Writable, Sealed, Quarantined };
struct ImageSlot {
    const void* owner;
    uint64_t base, generation, retired;
    uint32_t pages, allocated, installed, rx_pages, ro_pages;
    ImageState state;
    void** frames;
};
struct ImageTable {
    uint64_t link; // immutable parent entry apart from hardware A
    uint64_t* table;
};
ImagePhase g_image_phase{};
uint64_t g_image_start, g_image_end, g_image_next = 1;
uint64_t g_image_top_link, g_image_pd_link;
uint64_t* g_image_pdpt;
uint64_t* g_image_pd;
uint32_t g_image_count, g_image_first_table, g_image_table_count, g_image_cpus;
ImageSlot g_images[kModuleSlots];
ImageTable g_image_tables[kModuleTables];
ImageSlot* g_image_allocating;

bool module_image_va(uint64_t virt) {
    return g_image_start && virt >= g_image_start && virt < g_image_end;
}
bool module_image_overlap(uint64_t virt, uint64_t bytes) {
    return g_image_start && bytes && virt < g_image_end &&
        (virt >= g_image_start || bytes > g_image_start - virt);
}

// This arena owns only fresh native RAM. Keep it distinct from the
// ordinary temporary VMM arena and from all physical MMIO/probe services.
// No ordinary VMM entry may create or manipulate a scatter alias.
bool nvidia_ram_va(uint64_t virt) {
    return virt >= nvidia_ram::kBase && virt < nvidia_ram::kEnd;
}
bool nvidia_ram_overlap(uint64_t virt, uint64_t bytes) {
    if (!bytes || virt >= nvidia_ram::kEnd) return false;
    return virt >= nvidia_ram::kBase || bytes > nvidia_ram::kBase - virt;
}

#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
// Private, single-issuer device aperture lease. Keep the physical exclusion
// even between maps and forever on quarantine. No ordinary VMM path may
// create an alias or manipulate a leaf inside this arena while compiled in.
constexpr uint64_t kMaxOwnedBytes = 32ull << 20;
constexpr uint32_t kMaxOwnedRetired = 40; // <=17 PTs + <=2 PDs for 32MiB (+ guard)
struct OwnedAperture {
    uint64_t owner, physical, bytes;
    uint64_t offset, length, va, installed;
    owned_mmio::Access access;
    bool quarantined;
    uint32_t retired_count;
    uint64_t* retired[kMaxOwnedRetired];
};
OwnedAperture g_owned{};
uint64_t g_owned_next = kOwnedMmioBase + kPage;

bool spans_overlap(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    // All supplied ranges below have independently checked bounded ends.
    return n && m && a < b + m && b < a + n;
}
bool owned_arena_va(uint64_t virt) {
    return virt >= kOwnedMmioBase && virt < kOwnedMmioEnd;
}
bool owned_physical(uint64_t physical, uint64_t bytes) {
    return g_owned.owner && spans_overlap(physical, bytes, g_owned.physical, g_owned.bytes);
}
bool owned_generic_mmio_allowed(uint64_t physical, uint64_t bytes) {
    if (!bytes) return true;
    constexpr uint64_t limit = kAddress | (kPage - 1);
    if (physical > limit || bytes - 1 > limit - physical) return false;
    const uint64_t first = physical & ~(kPage - 1);
    const uint64_t last = (physical + bytes + kPage - 1) & ~(kPage - 1);
    if (owned_physical(first, last - first) || first > ~uint64_t(0) - g_hhdm ||
        last > ~uint64_t(0) - g_hhdm) return false;
    return !spans_overlap(g_hhdm + first, last - first,
                           kOwnedMmioBase, kOwnedMmioEnd - kOwnedMmioBase);
}
#endif

// Private user pin leases share the VMM lock with page-table changes. PMM
// retains the underlying order-0 frame independently of its PTE. Never store
// a Process* that could outlive exit, or give a raw frame to a device/user.
using PinAccess = user_pin::Access;
using PinResult = user_pin::Result;
using PinLease = user_pin::Lease;
using PinInfo = user_pin::Info;
struct PinRecord {
    PinRecord* next;
    const void* consumer;
    uint64_t id;
    uint64_t address; // original private VA span, not reused for backing lookup
    uint64_t* origin; // nulled before the source address space is destroyed
    uint32_t pid;
    uint32_t pages;
    PinAccess access;
}; // followed by `pages` entries of private native frame backing
PinRecord* g_pins;
uint32_t g_pinned_pages;
uint64_t g_next_pin_id = 1;

uint64_t* pin_frames(PinRecord* pin) { return reinterpret_cast<uint64_t*>(pin + 1); }

PinRecord* find_pin(const void* consumer, PinLease lease) {
    if (!consumer || !lease.id) return nullptr;
    for (auto* p = g_pins; p; p = p->next)
        if (p->id == lease.id && p->consumer == consumer) return p;
    return nullptr;
}

void retire_pins(uint64_t* space) {
    // g_vm_lock held. Existing leases hold frames but cannot be newly used
    // by a different process or a replacement image. No exit-time waiting.
    for (auto* p = g_pins; p; p = p->next)
        if (p->origin == space) p->origin = nullptr;
}

PinResult check_pin_owner(const PinRecord* p, const proc::Process* process) {
    if (!p) return PinResult::Stale;
    if (!p->origin) return PinResult::Retired;
    if (!process || p->origin != process->pml4 || p->pid != process->pid)
        return PinResult::Denied;
    return PinResult::Ok;
}

void pin_info(const PinRecord* p, PinInfo& out) {
    out = {p->pages, p->access, p->origin != nullptr};
}

// Called only for a stored, validated frame reference, not a user-supplied
// physical address. A failed put indicates a violated native invariant.
bool drop_pin(uint64_t physical) {
    bool returned = false;
    if (!pmm::user_backing::put(physical, returned))
        panic("vmm: missing private user backing pin");
    return returned;
}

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

// g_vm_lock held: validate every relevant level, not just a translation.
// PTEs must belong to this native address space and their backing must be
// explicitly tagged by PMM. Foreign object mappings and MMIO are excluded.
PinResult private_user_frame(uint64_t* t, uint64_t va, PinAccess access, uint64_t& physical) {
    if (!t || t == g_pml4 || va >= proc::kUserEnd) return PinResult::Denied;
    const uint64_t need = kPresent | kUser | (access == PinAccess::ReadWrite ? kWritable : 0);
    for (int level = 3; level > 0; --level) {
        uint64_t e = t[(va >> (12 + 9 * level)) & 0x1ff];
        if (!(e & kPresent)) return PinResult::NotMapped;
        if ((e & need) != need || (e & kHuge)) return PinResult::Denied;
        t = table(e);
    }
    uint64_t e = t[(va >> 12) & 0x1ff];
    if (!(e & kPresent)) return PinResult::NotMapped;
    if ((e & need) != need || (e & (kForeign | kWriteThrough | kCacheDisable | kPat4K | kGlobal)))
        return PinResult::Denied;
    physical = e & kAddress;
    return pmm::user_backing::mapped(physical) ? PinResult::Ok : PinResult::Denied;
}

void invalidate(uint64_t virt) { __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory"); }

// The checked SMP request acknowledges this CPU on the premise that its
// local invalidation has already finished. Pin execution to this same CPU
// from the local flush through the entire checked acknowledgement, including
// contention for the shootdown lock. A same-address-space scheduler switch
// need not reload CR3. The SMP spin path services remote requests with IF
// off, so concurrent invalidators can still acknowledge each other.
void invalidate_user_checked(uint64_t virt, uint64_t pages, const char* failure) {
    cpu::InterruptGuard same_cpu;
    smp::tlb_flush_local(virt, pages);
    if (!smp::tlb_shootdown_range_checked(virt, pages)) panic(failure);
}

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
    if (nvidia_ram_va(virt) || module_image_va(virt)) return false;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (owned_arena_va(virt) || owned_physical(phys & kAddress, kPage)) return false;
#endif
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
    if (nvidia_ram_va(virt) || module_image_va(virt)) return false;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (owned_arena_va(virt)) return false;
#endif
    uint64_t* pte = entry(virt, 0, false);
    if (!pte || !(*pte & kPresent)) return false;
    *pte = 0;
    invalidate_mapping(virt);
    return true;
}

bool protect(uint64_t virt, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    if (nvidia_ram_va(virt) || module_image_va(virt)) return false;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (owned_arena_va(virt)) return false;
#endif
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
    if (size > ~uint64_t(0) - (kPage - 1)) return false;
    uint64_t pages = (size + kPage - 1) / kPage;
    if (nvidia_ram_overlap(virt & ~(kPage - 1), pages * kPage) ||
        module_image_overlap(virt & ~(kPage - 1), pages * kPage)) return false;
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
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (!owned_generic_mmio_allowed(phys, size)) return nullptr;
#endif
    if (size > ~uint64_t(0) - phys || phys + size > ~uint64_t(0) - (kPage - 1)) return nullptr;
    uint64_t first = phys & ~(kPage - 1);
    uint64_t last = (phys + size + kPage - 1) & ~(kPage - 1);
    if (first > ~uint64_t(0) - g_hhdm || last > ~uint64_t(0) - g_hhdm ||
        nvidia_ram_overlap(g_hhdm + first, last - first) ||
        module_image_overlap(g_hhdm + first, last - first) ||
        module_image_va(g_hhdm + phys)) return nullptr;
    for (uint64_t p = first; p < last; p += kPage) {
        uint64_t* pte = entry(g_hhdm + p, 0, true);
        if (!pte || (*pte & kPresent)) continue;  // already reachable (RAM in the HHDM, or mapped earlier)
        *pte = p | leaf_flags(PageFlags::Write | PageFlags::Uncached, false);
        invalidate(g_hhdm + p);
    }
    return reinterpret_cast<void*>(g_hhdm + phys);
}

// ------------------------------------------------ authenticated native module image storage
namespace module_image {
namespace {
constexpr uint32_t image_top = (kModuleBase >> 39) & 0x1ff;
constexpr uint32_t image_middle = (kModuleBase >> 30) & 0x1ff;
static_assert(((kModuleBase - kPage) >> 30) == (kModuleBase >> 30));
static_assert(((kModuleLimit - 1) >> 30) == (kModuleBase >> 30));
static_assert((kKernelVirtualBase >> 30) == (kModuleBase >> 30));

[[noreturn]] void uncertain(ImageSlot& slot, const char* why) {
    slot.state = ImageState::Quarantined;
    panic(why); // never return detached or uncertain backing to PMM
}

bool valid_frame(const void* frame) {
    if (!frame || (reinterpret_cast<uint64_t>(frame) & (kPage - 1))) return false;
    const uint64_t phys = pmm::virt_to_phys(frame);
    return phys && !(phys & ~kAddress) && phys <= ~uint64_t(0) - g_hhdm &&
        pmm::phys_to_virt(phys) == frame;
}

// Separate reachability check for known native table backing. The walk is
// anchored in vmm::init's actual g_pml4, never an unproven candidate child;
// HHDM must use a different top-level branch from the module hierarchy.
// This supplements the boot-created/allocated table receipt, not a way to
// turn an arbitrary physical address into a trusted table.
bool known_table_frame(const void* frame) {
    if (!valid_frame(frame)) return false;
    const uint64_t va = reinterpret_cast<uint64_t>(frame);
    if (va > ~uint64_t(0) - (kPage - 1) || ((va >> 39) & 0x1ff) == image_top) return false;
    const uint64_t phys = pmm::virt_to_phys(frame);
    // g_vm_lock is recursive; first/last cover the exact aligned page.
    return translate(va) == phys && translate(va + kPage - 1) == phys + kPage - 1;
}

bool valid_parent(uint64_t e) {
    // Native boot tables are writable, present and WB. Intermediate U is
    // legitimate; supervisor-only protection is decided by the leaf.
    constexpr uint64_t allowed = kAddress | kPresent | kWritable | kUser | kAccessed;
    return (e & (kPresent | kWritable)) == (kPresent | kWritable) &&
        !(e & ~allowed) && known_table_frame(table(e));
}

// These table pointers are native boot-created or freshly allocated by
// register_catalogue. Compare the *actual* parent identity before using a
// saved child. Never follow a new/unknown, huge or nonpresent ancestor.
// CR3 is the current actual native root; its high-half entry is shared.
bool image_ancestry() {
    auto* current = table(cpu::read_cr3());
    return g_pml4 && g_image_pdpt && g_image_pd &&
        known_table_frame(current) &&
        (g_pml4[image_top] & ~kAccessed) == g_image_top_link &&
        (current[image_top] & ~kAccessed) == g_image_top_link &&
        (g_image_pdpt[image_middle] & ~kAccessed) == g_image_pd_link;
}

uint64_t* image_pte(uint64_t va) {
    if (!module_image_va(va) || (va & (kPage - 1)) || !image_ancestry()) return nullptr;
    const uint32_t index = (va >> 21) & 0x1ff;
    if (index < g_image_first_table || index - g_image_first_table >= g_image_table_count) return nullptr;
    const auto& pt = g_image_tables[index - g_image_first_table];
    if (!pt.table || (g_image_pd[index] & ~kAccessed) != pt.link) return nullptr;
    return &pt.table[(va >> 12) & 0x1ff];
}

bool zero_leaf(uint64_t va) {
    const auto* pte = image_pte(va);
    return pte && !*pte;
}

bool guards_clear(const ImageSlot& slot) {
    return zero_leaf(slot.base - kPage) && zero_leaf(slot.base + uint64_t(slot.pages) * kPage);
}

bool slot_absent(const ImageSlot& slot) {
    if (!guards_clear(slot)) return false;
    for (uint32_t i = 0; i < slot.pages; ++i)
        if (!zero_leaf(slot.base + uint64_t(i) * kPage)) return false;
    return true;
}

PageFlags expected_flags(const ImageSlot& slot, uint32_t i) {
    if (slot.state == ImageState::Writable) return PageFlags::Write;
    return i < slot.rx_pages ? PageFlags::Execute :
           i < slot.ro_pages ? PageFlags::None : PageFlags::Write;
}

bool slot_mapped(const ImageSlot& slot) {
    if ((slot.state != ImageState::Writable && slot.state != ImageState::Sealed) ||
        !slot.generation || !slot.frames || slot.allocated != slot.pages ||
        slot.installed != slot.pages || !guards_clear(slot)) return false;
    if (slot.state == ImageState::Sealed &&
        (!slot.rx_pages || slot.rx_pages > slot.ro_pages || slot.ro_pages > slot.pages)) return false;
    for (uint32_t i = 0; i < slot.pages; ++i) {
        const auto* pte = image_pte(slot.base + uint64_t(i) * kPage);
        if (!pte || !valid_frame(slot.frames[i]) ||
            (*pte & ~kLeafMutable) !=
                (pmm::virt_to_phys(slot.frames[i]) | leaf_flags(expected_flags(slot, i), false))) return false;
    }
    return true;
}

bool slot_idle(const ImageSlot& slot) {
    return slot.state == ImageState::Idle && !slot.generation && !slot.frames &&
        !slot.allocated && !slot.installed && !slot.rx_pages && !slot.ro_pages && slot_absent(slot);
}

ImageSlot* slot_for(const void* owner, uint32_t index) {
    return owner && index < g_image_count && g_images[index].owner == owner ? &g_images[index] : nullptr;
}

ImageSlot* lease_for(const void* owner, Lease lease) {
    auto* slot = slot_for(owner, lease.slot);
    return slot && lease.generation && slot->generation == lease.generation ? slot : nullptr;
}

// Boot.cpp calls the actual early platform loader BEFORE constructors,
// sti and smp_start. The one-way later transition is in drivers::init,
// after the sole AP-start call. A count of one alone never selects Early.
// Every actually launched CPU must be online before and after a runtime
// flush. Late/unacknowledged APs cannot authorize image-frame reuse.
bool complete_cpus() {
    if (!smp::g_percpu_ready || !g_image_cpus || g_image_cpus > smp::kMaxCpus ||
        smp::cpu_count() != g_image_cpus) return false;
    for (uint32_t i = 0; i < smp::kMaxCpus; ++i) {
        const bool online = __atomic_load_n(&smp::g_cpus[i].online, __ATOMIC_ACQUIRE);
        if (online != (i < g_image_cpus) ||
            (online && (smp::g_cpus[i].self != &smp::g_cpus[i] || smp::g_cpus[i].index != i))) return false;
    }
    auto* current = smp::this_cpu();
    return current && current->index < g_image_cpus && current == &smp::g_cpus[current->index];
}

bool context(const ImageSlot& slot, uint64_t flags) {
    if (!complete_cpus() || exc::state()->irq_depth) return false;
    if (g_image_phase == ImagePhase::Early)
        return &slot == &g_images[0] && !(flags & (1u << 9)) && smp::cpu_index() == 0;
    return g_image_phase == ImagePhase::Runtime && (flags & (1u << 9));
}

// Caller holds the IRQ-masking VMM SpinLock, from local invalidation
// through checked remote generation acknowledgement. No generic void
// shootdown and no return of frames on uncertain acknowledgement.
void flush(ImageSlot& slot) {
    if (!complete_cpus()) uncertain(slot, "vmm: module image CPU set uncertain");
    smp::tlb_flush_local(slot.base, slot.pages);
    if (!smp::tlb_shootdown_range_checked(slot.base, slot.pages) || !complete_cpus())
        uncertain(slot, "vmm: module image strict TLB acknowledgement failed");
}

// Sort only the private, not-yet-mapped actual PMM frame ledger. Ordering
// the fresh zeroed pages is immaterial to the subsequent image copy. An
// allocation-free heapsort avoids a quadratic IRQ-off duplicate scan.
void sift_frames(void** a, uint32_t root, uint32_t n) {
    while (root < n / 2) {
        uint32_t child = 2 * root + 1;
        if (child + 1 < n && reinterpret_cast<uint64_t>(a[child]) < reinterpret_cast<uint64_t>(a[child + 1])) ++child;
        if (reinterpret_cast<uint64_t>(a[root]) >= reinterpret_cast<uint64_t>(a[child])) break;
        void* tmp = a[root]; a[root] = a[child]; a[child] = tmp;
        root = child;
    }
}
void sort_frames(void** a, uint32_t n) {
    for (uint32_t i = n / 2; i; --i) sift_frames(a, i - 1, n);
    for (uint32_t i = n; i > 1; --i) {
        void* tmp = a[0]; a[0] = a[i - 1]; a[i - 1] = tmp;
        sift_frames(a, 0, i - 1);
    }
}

bool table_frame(const void* frame) {
    if (frame == g_pml4 || frame == g_image_pdpt || frame == g_image_pd ||
        frame == table(cpu::read_cr3())) return true;
    for (uint32_t i = 0; i < g_image_table_count; ++i)
        if (frame == g_image_tables[i].table) return true;
    return false;
}

bool ledger_known(const ImageSlot& slot) {
    if (!slot.frames || slot.allocated > slot.pages) return false;
    for (uint32_t i = 0; i < slot.allocated; ++i)
        if (!valid_frame(slot.frames[i]) || table_frame(slot.frames[i]) ||
            (i && reinterpret_cast<uint64_t>(slot.frames[i - 1]) >= reinterpret_cast<uint64_t>(slot.frames[i]))) return false;
    // Distinct backing across all actual outstanding module leases, too.
    for (uint32_t k = 0; k < g_image_count; ++k) {
        const auto& other = g_images[k];
        if (&other == &slot) continue;
        if (other.state == ImageState::Idle) {
            if (other.frames || other.generation || other.allocated || other.installed ||
                other.rx_pages || other.ro_pages) return false;
            continue;
        }
        if (!other.frames || !other.generation || other.allocated != other.pages ||
            other.installed != other.pages ||
            (other.state != ImageState::Writable && other.state != ImageState::Sealed)) return false;
        uint32_t i = 0, j = 0;
        while (i < slot.allocated && j < other.allocated) {
            const auto a = reinterpret_cast<uint64_t>(slot.frames[i]);
            const auto b = reinterpret_cast<uint64_t>(other.frames[j]);
            if (a == b) return false;
            if (a < b) ++i; else ++j;
        }
    }
    return true;
}

// Under VMM lock, only after actual leaf absence and checked retirement,
// or never-mapped allocation failure. Free actual saved pointers, not a
// physical address recovered from a translation. Heap storage is returned
// separately, outside g_vm_lock (heap growth itself uses VMM).
void** return_frames(ImageSlot& slot, bool retired_image) {
    if (!slot.generation || slot.generation <= slot.retired || !slot_absent(slot) || !ledger_known(slot))
        uncertain(slot, "vmm: module image backing ownership uncertain");
    void** ledger = slot.frames;
    for (uint32_t i = 0; i < slot.allocated; ++i) pmm::free_page(ledger[i]);
    if (retired_image) slot.retired = slot.generation;
    slot.frames = nullptr;
    slot.generation = 0;
    slot.allocated = slot.installed = slot.rx_pages = slot.ro_pages = 0;
    slot.state = ImageState::Idle;
    return ledger;
}
} // namespace

void register_catalogue(const uint64_t* bases, const void* const* owners, uint32_t count) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(g_vm_lock);
    if (g_image_phase != ImagePhase::Cold || !g_ready || !g_pml4 || !smp::g_percpu_ready ||
        (irq.flags & (1u << 9)) || smp::cpu_index() || exc::state()->irq_depth ||
        !bases || !owners || !count || count > kModuleSlots || bases[0] != kModuleBase ||
        bases[count] > kModuleLimit || table(cpu::read_cr3()) != g_pml4)
        panic("vmm: invalid early native module catalogue");
    g_image_cpus = 1;
    if (!complete_cpus() || !known_table_frame(g_pml4))
        panic("vmm: module catalogue BSP root or CPU phase invalid");
    for (uint32_t i = 0; i < count; ++i) {
        if (!owners[i] || (bases[i + 1] & (kPage - 1)) || bases[i + 1] <= bases[i] ||
            bases[i + 1] - bases[i] < 2 * kPage || bases[i + 1] > kModuleLimit ||
            bases[i + 1] - bases[i] - kPage > ~uint32_t(0))
            panic("vmm: invalid native module catalogue extent");
        for (uint32_t j = 0; j < i; ++j)
            if (owners[i] == owners[j]) panic("vmm: duplicate native module slot owner");
        g_images[i].owner = owners[i];
        g_images[i].base = bases[i];
        g_images[i].pages = uint32_t((bases[i + 1] - bases[i]) / kPage - 1);
    }
    g_image_count = count;
    g_image_start = bases[0] - kPage;
    g_image_end = bases[count];
    // The shared PML4/PDPT/PD path was built by vmm::init for the actual
    // kernel sections. Do not adopt an unknown existing module PT, even
    // if a leaf translation appears absent. The exact intersected PDEs
    // must be zero, outside the kernel and its symbols.
    if (reinterpret_cast<uint64_t>(__symbols_end) > (g_image_start & ~(kLargePage - 1)) ||
        !valid_parent(g_pml4[image_top])) panic("vmm: module image kernel ancestry invalid");
    g_image_top_link = g_pml4[image_top] & ~kAccessed;
    g_image_pdpt = table(g_image_top_link);
    if (g_image_pdpt == g_pml4 || !valid_parent(g_image_pdpt[image_middle])) panic("vmm: module image PD ancestry invalid");
    g_image_pd_link = g_image_pdpt[image_middle] & ~kAccessed;
    g_image_pd = table(g_image_pd_link);
    if (g_image_pd == g_pml4 || g_image_pd == g_image_pdpt)
        panic("vmm: module image table ancestry aliases");
    g_image_first_table = (g_image_start >> 21) & 0x1ff;
    const uint32_t last = ((g_image_end - 1) >> 21) & 0x1ff;
    if (last < g_image_first_table || last - g_image_first_table >= kModuleTables)
        panic("vmm: module image table extent invalid");
    const uint32_t tables = last - g_image_first_table + 1;
    for (uint32_t i = 0; i < tables; ++i)
        if (g_image_pd[g_image_first_table + i]) panic("vmm: module image catalogue overlaps a native table");
    // Keep these actual lower tables for the kernel lifetime, as for
    // existing non-temporary kernel mappings. Table OOM remains fatal
    // during boot; no module data frame or leaf is yet admitted.
    for (uint32_t i = 0; i < tables; ++i) {
        auto* pt = new_table();
        if (!known_table_frame(pt) || table_frame(pt)) panic("vmm: invalid module image PT backing");
        for (uint32_t j = 0; j < 512; ++j)
            if (pt[j]) panic("vmm: nonzero fresh module image PT");
        const uint64_t link = pmm::virt_to_phys(pt) | kPresent | kWritable | kUser;
        g_image_tables[i] = {link, pt};
        g_image_pd[g_image_first_table + i] = link;
        ++g_image_table_count;
    }
    for (uint32_t i = 0; i < count; ++i)
        if (!slot_idle(g_images[i])) panic("vmm: populated native module image or guard before load");
    g_image_phase = ImagePhase::Early;
}

void finish_early() {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(g_vm_lock);
    if (g_image_phase != ImagePhase::Early || !context(g_images[0], irq.flags) ||
        g_image_allocating || g_images[0].state != ImageState::Sealed || !slot_mapped(g_images[0]))
        panic("vmm: early platform image ownership invalid");
    g_image_phase = ImagePhase::Between;
}

void enter_runtime() {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(g_vm_lock);
    const uint32_t started = smp::cpu_count();
    if (g_image_phase != ImagePhase::Between || !g_ready || !smp::g_percpu_ready ||
        !(irq.flags & (1u << 9)) || exc::state()->irq_depth || !started || started > smp::kMaxCpus)
        panic("vmm: invalid native module runtime phase");
    g_image_cpus = started;
    g_image_phase = ImagePhase::Runtime;
}

Result acquire(const void* owner, uint32_t index, Lease& out) {
    uint32_t pages;
    {
        cpu::InterruptGuard irq;
        sync::ScopedLock guard(g_vm_lock);
        auto* slot = slot_for(owner, index);
        if (!slot || out.generation || out.slot || g_image_allocating || !slot_idle(*slot))
            panic("vmm: duplicate or unknown native module image owner");
        if (!context(*slot, irq.flags)) return Result::Unavailable;
        if (!g_image_next || g_image_next == ~uint64_t(0)) return Result::Limit;
        pages = slot->pages;
    }
    // Actual frame ledger and zeroed data frames are allocated outside the
    // VMM lock, before any image leaf is installed. No table allocation or
    // other fallible operation remains once leaf installation begins.
    auto** frames = static_cast<void**>(heap::alloc_zeroed(uint64_t(pages) * sizeof(void*)));
    if (!frames) return Result::NoMemory;
    ImageSlot* slot;
    {
        sync::ScopedLock guard(g_vm_lock);
        slot = slot_for(owner, index);
        if (!slot || slot->pages != pages || g_image_allocating || !slot_idle(*slot) ||
            !g_image_next || g_image_next == ~uint64_t(0))
            panic("vmm: module image owner changed before allocation");
        slot->frames = frames;
        slot->generation = g_image_next++;
        slot->state = ImageState::Allocating;
        g_image_allocating = slot;
    }
    // Actual loader serialization and the Allocating reservation ensure
    // only this caller writes the private ledger until it is complete.
    uint32_t allocated = 0;
    for (; allocated < pages; ++allocated) {
        frames[allocated] = pmm::alloc_page();
        if (!frames[allocated]) break;
    }
    sort_frames(frames, allocated);
    Result result = Result::NoMemory;
    {
        cpu::InterruptGuard irq;
        sync::ScopedLock guard(g_vm_lock);
        slot->allocated = allocated;
        if (g_image_allocating != slot || slot->state != ImageState::Allocating ||
            slot->frames != frames || !slot_absent(*slot) || !ledger_known(*slot))
            uncertain(*slot, "vmm: module image allocation ownership uncertain");
        const bool authorized = context(*slot, irq.flags);
        if (allocated == pages && authorized) {
            for (uint32_t i = 0; i < pages; ++i) {
                auto* pte = image_pte(slot->base + uint64_t(i) * kPage);
                if (!pte || *pte) uncertain(*slot, "vmm: module image leaf changed during installation");
                *pte = pmm::virt_to_phys(frames[i]) | leaf_flags(PageFlags::Write, false);
                ++slot->installed;
            }
            slot->state = ImageState::Writable;
            if (!slot_mapped(*slot)) uncertain(*slot, "vmm: module image writable layout invalid");
            flush(*slot);
            g_image_allocating = nullptr;
            out = {slot->generation, index};
            return Result::Ok;
        }
        // No leaf was installed. Even a partial PMM allocation is
        // returned only after validating every actual obtained frame.
        if (!authorized) result = Result::Unavailable;
        frames = return_frames(*slot, false);
        g_image_allocating = nullptr;
    }
    heap::free(frames);
    return result;
}

void seal(const void* owner, Lease lease, uint32_t rx_end, uint32_t ro_end) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(g_vm_lock);
    auto* slot = lease_for(owner, lease);
    if (!slot) panic("vmm: unknown native module image seal owner");
    if (!context(*slot, irq.flags) || g_image_allocating ||
        slot->state != ImageState::Writable || !slot_mapped(*slot) ||
        !rx_end || rx_end > ro_end || ro_end > uint64_t(slot->pages) * kPage ||
        ((rx_end | ro_end) & (kPage - 1)))
        uncertain(*slot, "vmm: native module image seal state invalid");
    slot->rx_pages = rx_end / kPage;
    slot->ro_pages = ro_end / kPage;
    slot->state = ImageState::Sealed;
    for (uint32_t i = 0; i < slot->ro_pages; ++i) {
        auto* pte = image_pte(slot->base + uint64_t(i) * kPage);
        if (!pte || (*pte & ~kLeafMutable) !=
            (pmm::virt_to_phys(slot->frames[i]) | leaf_flags(PageFlags::Write, false)))
            uncertain(*slot, "vmm: module image leaf changed during sealing");
        *pte = pmm::virt_to_phys(slot->frames[i]) | leaf_flags(expected_flags(*slot, i), false);
    }
    if (!slot_mapped(*slot)) uncertain(*slot, "vmm: sealed native module image invalid");
    flush(*slot); // exact verified RX/R/RW module aliases, before calling entry
}

void retire(const void* owner, Lease& lease) {
    void** frames;
    {
        cpu::InterruptGuard irq;
        sync::ScopedLock guard(g_vm_lock);
        auto* slot = lease_for(owner, lease);
        if (!slot) panic("vmm: unknown native module image retirement owner");
        if (!context(*slot, irq.flags) || g_image_allocating || slot->state != ImageState::Sealed ||
            !slot_mapped(*slot) || !ledger_known(*slot))
            uncertain(*slot, "vmm: native module image retirement state invalid");
        // All leaves/guards/owners validated BEFORE clearing any. Keep
        // the known shared lower tables installed and their neighbors
        // untouched. Only the actual complete checked TLB acknowledgement
        // permits data-frame return and reuse of this fixed VA slot.
        for (uint32_t i = 0; i < slot->pages; ++i) {
            auto* pte = image_pte(slot->base + uint64_t(i) * kPage);
            if (!pte || (*pte & ~kLeafMutable) !=
                (pmm::virt_to_phys(slot->frames[i]) | leaf_flags(expected_flags(*slot, i), false)))
                uncertain(*slot, "vmm: module image leaf changed during retirement");
            *pte = 0;
        }
        if (!slot_absent(*slot)) uncertain(*slot, "vmm: native module image withdrawal invalid");
        flush(*slot);
        frames = return_frames(*slot, true);
        lease = {};
    }
    heap::free(frames);
}

bool idle(const void* owner, uint32_t index, uint64_t* retired_generation) {
    sync::ScopedLock guard(g_vm_lock);
    auto* slot = slot_for(owner, index);
    if (!slot || !slot_idle(*slot)) return false;
    if (retired_generation) *retired_generation = slot->retired;
    return true;
}
bool live(const void* owner, Lease lease) {
    sync::ScopedLock guard(g_vm_lock);
    auto* slot = lease_for(owner, lease);
    return slot && slot->state == ImageState::Sealed && slot_mapped(*slot);
}
} // namespace module_image

// ------------------------------------------------------------------ owned native scatter RAM
namespace nvidia_ram {
namespace {
enum class RamState : uint8_t { Installing, Live, Quarantined };
struct RamRecord {
    RamRecord* next;
    const void* consumer;
    uint64_t id, base;
    uint32_t pages, installed, retired_count, retired_capacity;
    RamState state;
    bool low_only; // CPU physical constraint, never a DMA grant
}; // followed by the actual HHDM frame pointers and retired table pointers
RamRecord* g_ram;
uint64_t g_ram_id = 1;
uint64_t g_ram_next = kBase + kPage; // monotonically consume a guard on every incarnation

void** frames(RamRecord* r) { return reinterpret_cast<void**>(r + 1); }
uint64_t** retired(RamRecord* r) { return reinterpret_cast<uint64_t**>(frames(r) + r->pages); }
uint64_t bytes(const RamRecord* r) { return uint64_t(r->pages) * kPage; }
Lease describe(const RamRecord* r) { return {r->id, r->base, r->pages}; }
bool empty(const Lease& l) { return !l.id && !l.base && !l.pages; }

RamRecord* find_locked(const void* consumer, Lease l) {
    if (!consumer || !l.id || !l.base || !l.pages) return nullptr;
    for (auto* r = g_ram; r; r = r->next)
        if (r->consumer == consumer && r->id == l.id && r->base == l.base && r->pages == l.pages) return r;
    return nullptr;
}
void unlink_locked(RamRecord* r) {
    auto** link = &g_ram;
    while (*link && *link != r) link = &(*link)->next;
    if (!*link) panic("vmm: lost native scatter owner");
    *link = r->next;
}

// Actual owned frame pointers only; no user/device/address-to-PMM import.
// Call after successful withdrawal and unlink, or before publishing any PTE.
uint32_t discard(RamRecord* r) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < r->pages; ++i) if (frames(r)[i]) {
        pmm::free_page(frames(r)[i]);
        ++count;
    }
    heap::free(r);
    return count;
}
RamRecord* allocate_record(uint32_t pages, bool low_only) {
    // Worst-case intersected PTs + PDs, including unaligned start and an
    // empty partial table path created before a failed leaf allocation.
    const uint32_t tables = (pages + 511) / 512 + (pages + 262143) / 262144 + 4;
    auto* r = static_cast<RamRecord*>(heap::alloc_zeroed(sizeof(RamRecord) +
                    uint64_t(pages) * sizeof(void*) + uint64_t(tables) * sizeof(uint64_t*)));
    if (!r) return nullptr;
    r->pages = pages;
    r->retired_capacity = tables;
    r->low_only = low_only;
    for (uint32_t i = 0; i < pages; ++i) {
        // There is no fallback to normal/high frames when low memory is
        // unavailable. A partial allocation is discarded before mapping.
        frames(r)[i] = low_only ? pmm::alloc_order_below_4g(0) : pmm::alloc_page();
        if (!frames(r)[i]) { (void)discard(r); return nullptr; }
        const uint64_t phys = pmm::virt_to_phys(frames(r)[i]);
        if (!phys || (phys & ~kAddress) ||
            (low_only && (phys >= pmm::kLowRamLimit || kPage > pmm::kLowRamLimit - phys)))
            panic("vmm: invalid native scatter PMM frame");
    }
    return r;
}

bool absent(uint64_t v) { return translate(v) == ~uint64_t(0); }
bool leaf_matches(RamRecord* r, uint32_t i) {
    auto* pte = entry(r->base + uint64_t(i) * kPage, 0, false);
    // The CPU alone is allowed to update accessed/dirty in this leaf.
    constexpr uint64_t varying = (1ull << 5) | (1ull << 6);
    const uint64_t phys = pmm::virt_to_phys(frames(r)[i]);
    if (r->low_only && (phys >= pmm::kLowRamLimit || kPage > pmm::kLowRamLimit - phys)) return false;
    uint64_t expected = phys | leaf_flags(PageFlags::Write, false);
    return pte && (*pte & ~varying) == expected;
}
bool guard_pages_clear(const RamRecord* r) {
    return absent(r->base - kPage) && absent(r->base + bytes(r));
}

// Detach only empty lower tables intersecting this range. Neighboring
// live mappings may share a PT/PD; the high-half PDPT itself is shared by
// every process root and must remain installed for the kernel lifetime.
bool detach_empty_tables(RamRecord* r) {
    const uint64_t end = r->base + bytes(r);
    for (int level = 1; level <= 2; ++level) {
        const uint64_t span = 1ull << (12 + 9 * level);
        for (uint64_t v = r->base; v < end; v = (v & ~(span - 1)) + span) {
            auto* parent = entry(v, level, false);
            if (!parent || !(*parent & kPresent)) continue;
            if (*parent & kHuge) return false;
            auto* child = table(*parent);
            unsigned i = 0;
            while (i < 512 && !(child[i] & kPresent)) ++i;
            if (i != 512) continue;
            if (r->retired_count >= r->retired_capacity) return false;
            retired(r)[r->retired_count++] = child;
            *parent = 0;
        }
    }
    return true;
}

struct RollbackProof {
    bool injected, acknowledged;
    uint64_t base;
    uint32_t pages, installed, returned_tables, returned_frames;
};
// g_vm_lock held (IRQs masked on the same CPU). Before touching anything,
// validate the exact complete owned prefix plus never-installed suffix and
// guard pages. On uncertain state/ack, retain ALL data and detached table
// frames in the record, never free/reuse an individual prefix optimistically.
bool withdraw_locked(RamRecord* r, bool force_quarantine, RollbackProof* proof) {
    if (r->installed > r->pages || !guard_pages_clear(r)) {
        r->state = RamState::Quarantined;
        return false;
    }
    for (uint32_t i = 0; i < r->pages; ++i) {
        const bool known = i < r->installed ? leaf_matches(r, i) : absent(r->base + uint64_t(i) * kPage);
        if (!known) { r->state = RamState::Quarantined; return false; }
    }
    for (uint32_t i = 0; i < r->installed; ++i)
        *entry(r->base + uint64_t(i) * kPage, 0, false) = 0;
    const bool detached = detach_empty_tables(r);
    smp::tlb_flush_local(r->base, r->pages);
    const bool ack = smp::tlb_shootdown_range_checked(r->base, r->pages);
    if (!detached || !ack || force_quarantine) {
        // Some tables may already have been detached, but their pointers
        // and all RAM remain owned by this permanently quarantined record.
        r->state = RamState::Quarantined;
        return false;
    }
    if (proof) {
        proof->acknowledged = true;
        proof->returned_tables = r->retired_count;
    }
    for (uint32_t i = 0; i < r->retired_count; ++i) {
        pmm::free_page(retired(r)[i]);
        --g_table_pages;
    }
    r->retired_count = 0;
    r->installed = 0;
    return true;
}

// Only the private integration fixture can set fail_after/proof. Ordinary
// calls cannot select any injection or substitute frames/addresses.
Result acquire_impl(const void* consumer, uint32_t pages, Lease& out, bool low_only,
                    uint32_t fail_after, RollbackProof* proof) {
    if (!consumer || !pages || pages > kMaxPages || !empty(out) || !g_ready || !g_nx ||
        (smp::g_percpu_ready && exc::state()->irq_depth)) return Result::Invalid;
    RamRecord* r = allocate_record(pages, low_only); // outside VMM lock; heap may grow via VMM
    if (!r) return Result::NoMemory;
    Result result = Result::NoMemory;
    {
        sync::ScopedLock guard(g_vm_lock);
        if (!g_ready || !g_nx) result = Result::Invalid;
        else if (!g_ram_id || g_ram_next >= kEnd - kPage || bytes(r) > kEnd - g_ram_next - kPage)
            result = Result::Limit;
        else {
            r->consumer = consumer;
            r->id = g_ram_id++;
            r->base = g_ram_next;
            g_ram_next += bytes(r) + kPage;
            r->state = RamState::Installing;
            r->next = g_ram;
            g_ram = r;
            if (proof) { proof->base = r->base; proof->pages = pages; }
            if (!guard_pages_clear(r)) { r->state = RamState::Quarantined; return Result::Quarantined; }
            for (uint32_t i = 0; i < pages; ++i) if (!absent(r->base + uint64_t(i) * kPage)) {
                r->state = RamState::Quarantined; return Result::Quarantined;
            }
            for (uint32_t i = 0; i < pages; ++i) {
                auto* pte = entry_in(root(), r->base + uint64_t(i) * kPage, 0, true, true);
                if (!pte) break;
                if (*pte & kPresent) { r->state = RamState::Quarantined; return Result::Quarantined; }
                // Controlled fixture failure after the real prefix and
                // actual creation of the next path, never a fake TLB ack.
                if (proof && i == fail_after) { proof->injected = true; break; }
                *pte = pmm::virt_to_phys(frames(r)[i]) | leaf_flags(PageFlags::Write, false);
                ++r->installed;
            }
            if (r->installed == pages) {
                if (!guard_pages_clear(r)) { r->state = RamState::Quarantined; return Result::Quarantined; }
                for (uint32_t i = 0; i < pages; ++i) if (!leaf_matches(r, i)) {
                    r->state = RamState::Quarantined; return Result::Quarantined;
                }
                // Complete publication, same CPU under g_vm_lock. Even a
                // fresh monotonic kernel VA gets a real global shootdown.
                smp::tlb_flush_local(r->base, r->pages);
                if (!smp::tlb_shootdown_range_checked(r->base, r->pages)) {
                    (void)withdraw_locked(r, true, nullptr);
                    return Result::Quarantined;
                }
                r->state = RamState::Live;
                out = describe(r);
                return Result::Ok;
            }
            if (proof) proof->installed = r->installed;
            if (!withdraw_locked(r, false, proof)) return Result::Quarantined;
            unlink_locked(r);
        }
    }
    const uint32_t returned = discard(r); // no owned alias after verified rollback (or never mapped)
    if (proof) proof->returned_frames = returned;
    return result;
}
} // namespace

Result acquire(const void* consumer, uint32_t pages, Lease& out) {
    return acquire_impl(consumer, pages, out, false, ~uint32_t(0), nullptr);
}
Result acquire_below_4g(const void* consumer, uint32_t pages, Lease& out) {
    return acquire_impl(consumer, pages, out, true, ~uint32_t(0), nullptr);
}
Result physical(const void* consumer, Lease lease, uint32_t index, uint64_t& out) {
    if (index >= lease.pages) return Result::Invalid;
    sync::ScopedLock guard(g_vm_lock);
    auto* r = find_locked(consumer, lease);
    if (!r) return Result::Stale;
    if (r->state == RamState::Quarantined) return Result::Quarantined;
    if (r->state != RamState::Live) return Result::Stale;
    if (!leaf_matches(r, index)) { r->state = RamState::Quarantined; return Result::Quarantined; }
    out = pmm::virt_to_phys(frames(r)[index]);
    return Result::Ok;
}
Result release(const void* consumer, Lease& lease) {
    // A real native owner retires its range from thread/boot context, not a
    // hard ISR interrupted over unrelated work. Leave the lease on refusal.
    if (smp::g_percpu_ready && exc::state()->irq_depth) return Result::Invalid;
    RamRecord* r;
    {
        sync::ScopedLock guard(g_vm_lock);
        r = find_locked(consumer, lease);
        if (!r) return Result::Stale;
        if (r->state == RamState::Quarantined) return Result::Quarantined;
        if (r->state != RamState::Live) return Result::Stale;
        if (r->installed != r->pages) { r->state = RamState::Quarantined; return Result::Quarantined; }
        if (!withdraw_locked(r, false, nullptr)) return Result::Quarantined;
        unlink_locked(r);
        lease = {};
    }
    // The alias and empty lower tables have completed strict retirement.
    // The VA is never reused. Data-frame return and heap free need no VMM lock.
    (void)discard(r);
    return Result::Ok;
}
bool consumer_records_idle(const void* consumer) {
    if (!consumer || !g_ready || !smp::g_percpu_ready || exc::state()->irq_depth) return false;
    sync::ScopedLock guard(g_vm_lock);
    // Include every linked state. In particular a quarantined acquisition
    // may have returned no lease while still retaining its native record.
    for (const auto* r = g_ram; r; r = r->next)
        if (r->consumer == consumer) return false;
    return true;
}
bool diagnostic_rollback() {
    if (!sysinfo::integration_test_requested()) return false;
    static uint8_t owner;
    if (!consumer_records_idle(&owner)) return false;
    Lease live{};
    if (acquire(&owner, 1, live) != Result::Ok) {
        if (!consumer_records_idle(&owner)) panic("vmm: scatter diagnostic retained an unreturned owner");
        return false;
    }
    const bool observed_live = !consumer_records_idle(&owner);
    // Real live owned alias and its empty guard: the generic kernel API
    // must not mutate this arena. Test this inside the kernel, so the
    // module needs no new generic VMM mutation capability/import.
    if (unmap(live.base) || protect(live.base, PageFlags::None) ||
        map_fresh(live.base - kPage, kPage, PageFlags::Write))
        panic("vmm: ordinary operation accepted owned NVIDIA scatter arena");
    const auto retired_live = release(&owner, live);
    if (!consumer_records_idle(&owner)) panic("vmm: scatter diagnostic retained live backing");
    if (!observed_live || retired_live != Result::Ok || !empty(live)) return false;
    constexpr uint32_t pages = 514, prefix = 513;
    Lease lease{};
    RollbackProof proof{};
    const auto status = acquire_impl(&owner, pages, lease, false, prefix, &proof);
    if (!consumer_records_idle(&owner)) panic("vmm: scatter rollback retained a native owner");
    if (status != Result::NoMemory || !empty(lease) || !proof.injected || !proof.acknowledged ||
        !proof.base || proof.pages != pages || proof.installed != prefix ||
        proof.returned_frames != pages || !proof.returned_tables) return false;
    sync::ScopedLock guard(g_vm_lock);
    for (auto* r = g_ram; r; r = r->next) if (r->base == proof.base) return false;
    for (uint32_t i = 0; i < pages; ++i) if (!absent(proof.base + uint64_t(i) * kPage)) return false;
    return absent(proof.base - kPage) && absent(proof.base + uint64_t(pages) * kPage);
}
} // namespace nvidia_ram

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
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (owned_physical(phys, bytes)) return false;
#endif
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


#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
namespace owned_mmio {
namespace {
// Scan native page-table *entries*, not device memory. Reject on any alias
// (even identically UC), malformed/unknown table level or bounded-work
// exhaustion. The fixture is before userspace, with every boot CPU online;
// no process-specific lower-half root can contain an unobserved mapping.
constexpr uint64_t kAliasWalkBudget = 2ull << 20;
bool no_alias_table(uint64_t* t, int level, uint32_t first, uint64_t physical,
                    uint64_t bytes, uint64_t& budget) {
    for (uint32_t i = first; i < 512; ++i) {
        if (!budget) return false;
        --budget;
        uint64_t e = t[i];
        if (!(e & kPresent)) continue;
        if (!level || ((e & kHuge) && (level == 1 || level == 2))) {
            const uint64_t size = 1ull << (12 + level * 9);
            const uint64_t base = e & kAddress & ~(size - 1);
            if (spans_overlap(physical, bytes, base, size)) return false;
            continue;
        }
        if ((e & kHuge) || !(e & kAddress) ||
            !no_alias_table(table(e), level - 1, 0, physical, bytes, budget)) return false;
    }
    return true;
}

bool fixture_vm_ready() {
    // This is a private pre-userspace lease, not a new public raw MMIO API.
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    return (cr0 & (1ull << 16)) && device_mmio::fixture_profile_authorized() && g_ready && g_nx && g_wc &&
           g_pml4 && (cpu::read_cr3() & kAddress) == pmm::virt_to_phys(g_pml4) &&
           smp::online_count() == arch::smp_started() &&
           // The selected PAT index 3 must mean strong UC, not UC- or WC.
           ((rdmsr(0x277) >> 24) & 0xff) == 0;
}

bool aperture_range(uint64_t physical, uint64_t bytes) {
    constexpr uint64_t limit = 1ull << 52;
    return physical >= (1ull << 20) && bytes && bytes <= kMaxOwnedBytes &&
           !(physical & (kPage - 1)) && !(bytes & (kPage - 1)) &&
           physical < limit && bytes <= limit - physical;
}
bool map_range(uint64_t offset, uint64_t bytes, Access access) {
    return (access == Access::ReadOnly || access == Access::ReadWrite) &&
           bytes && !(offset & (kPage - 1)) && !(bytes & (kPage - 1)) &&
           offset < g_owned.bytes && bytes <= g_owned.bytes - offset;
}
bool owner_matches(uint64_t owner) {
    return owner && g_owned.owner == owner && !g_owned.quarantined;
}
bool mapping_matches(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t va) {
    return owner_matches(owner) && g_owned.va && g_owned.va == va &&
           g_owned.offset == offset && g_owned.length == bytes && g_owned.access == access;
}

bool owned_leaf(uint64_t va, uint64_t phys, Access access) {
    if (!owned_arena_va(va) || !g_nx) return false;
    auto* t = root();
    auto* active = table(cpu::read_cr3());
    uint32_t slot = (va >> 39) & 0x1ffu;
    uint64_t top = t[slot];
    // All kernel-half top-level entries were installed before user roots
    // can copy them. The dedicated arena must be supervisor at the top.
    if ((top & (kPresent | kWritable | kUser | kHuge)) != (kPresent | kWritable) ||
        (active[slot] & (kAddress | kPresent | kWritable | kUser | kHuge)) !=
        (top & (kAddress | kPresent | kWritable | kUser | kHuge))) return false;
    for (int l = 3; l > 0; --l) {
        uint64_t e = t[(va >> (12 + 9*l)) & 0x1ff];
        if ((e & (kPresent | kWritable | kHuge)) != (kPresent | kWritable)) return false;
        t = table(e);
    }
    uint64_t e = t[(va >> 12) & 0x1ff];
    constexpr uint64_t fields = kAddress | kPresent | kWritable | kGlobal | kUser | kNoExecute |
                                kPat4K | kWriteThrough | kCacheDisable | kForeign;
    const uint64_t required = phys | kPresent | kGlobal | kNoExecute | kWriteThrough | kCacheDisable |
                              (access == Access::ReadWrite ? kWritable : 0);
    return (e & fields) == required;
}

bool valid_locked(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t va) {
    if (!mapping_matches(owner, offset, bytes, access, va) || g_owned.installed != bytes ||
        translate(va - kPage) != ~0ull || translate(va + bytes) != ~0ull)
        return false;
    for (uint64_t off = 0; off < bytes; off += kPage)
        if (!owned_leaf(va + off, g_owned.physical + offset + off, access)) return false;
    return true;
}

// Withdraw only the exact installed prefix, including empty partial table
// paths from allocation failure. Keep explicitly recorded detached frames and
// the entire aperture/VA on any unverified generation. Never use the generic
// void shootdown/unmap/reclaim path for an owned mapping.
bool withdraw(bool force_quarantine) {
    const uint64_t va = g_owned.va, bytes = g_owned.length;
    bool known = va && bytes && g_owned.installed <= bytes;
    if (!known) {
        g_owned.quarantined = true;
        return false;
    }
    for (uint64_t off = 0; off < g_owned.installed; off += kPage) {
        uint64_t* pte = entry(va + off, 0, false);
        if (!pte || !owned_leaf(va + off, g_owned.physical + g_owned.offset + off, g_owned.access)) {
            known = false;
            continue; // no guessing or clearing someone else's mapping
        }
        *pte = 0;
    }
    for (uint64_t off = 0; off < bytes; off += kPage) {
        for (int level = 1; level <= 2; ++level) {
            auto* parent = entry(va + off, level, false);
            if (!parent || !(*parent & kPresent)) continue;
            if (*parent & kHuge) { known = false; break; }
            auto* child = table(*parent);
            uint32_t i = 0;
            while (i < 512 && !(child[i] & kPresent)) ++i;
            if (i != 512) break;
            if (g_owned.retired_count >= kMaxOwnedRetired) { known = false; break; }
            g_owned.retired[g_owned.retired_count++] = child;
            *parent = 0;
        }
    }
    smp::tlb_flush_local(va, bytes / kPage);
    const bool acknowledged = smp::tlb_shootdown_range_checked(va, bytes / kPage);
    if (!known || !acknowledged || force_quarantine) {
        g_owned.quarantined = true;
        return false; // detached table pages are retained; VA/PA not reusable
    }
    for (uint32_t i = 0; i < g_owned.retired_count; ++i) {
        pmm::free_page(g_owned.retired[i]);
        g_owned.retired[i] = nullptr;
        --g_table_pages;
    }
    g_owned.retired_count = 0;
    g_owned.offset = g_owned.length = g_owned.va = g_owned.installed = 0;
    return true;
}
} // namespace

Result acquire(uint64_t owner, uint64_t physical, uint64_t bytes) {
    // No process roots exist in this one issuer's boot phase. Check before
    // taking the VMM lock, rather than introducing proc->VMM lock inversion.
    if (!owner || proc::current() || proc::count() || !aperture_range(physical, bytes))
        return Result::Denied;
    sync::ScopedLock guard(g_vm_lock);
    if (g_owned.owner || !fixture_vm_ready()) return Result::Denied;
    for (uint32_t i = 0; i < 256; ++i)
        if (g_pml4[i] & kPresent) return Result::Denied;
    uint64_t budget = kAliasWalkBudget;
    if (!no_alias_table(g_pml4, 3, 256, physical, bytes, budget)) return Result::Denied;
    g_owned.owner = owner;
    g_owned.physical = physical;
    g_owned.bytes = bytes;
    return Result::Ok;
}

Result map(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t& virtual_base) {
    sync::ScopedLock guard(g_vm_lock);
    if (!owner_matches(owner) || !fixture_vm_ready() || g_owned.va || virtual_base ||
        !map_range(offset, bytes, access) || g_owned_next >= kOwnedMmioEnd ||
        bytes > kOwnedMmioEnd - g_owned_next - kPage) return Result::Denied;
    const uint64_t va = g_owned_next;
    // VA is consumed (including a guard page) even if allocation fails.
    g_owned_next += bytes + kPage;
    if (translate(va - kPage) != ~0ull || translate(va + bytes) != ~0ull) {
        g_owned.quarantined = true;
        return Result::Quarantined;
    }
    for (uint64_t off = 0; off < bytes; off += kPage) {
        if (translate(va + off) != ~0ull) {
            g_owned.quarantined = true;
            return Result::Quarantined;
        }
    }
    g_owned.va = va;
    g_owned.offset = offset;
    g_owned.length = bytes;
    g_owned.access = access;
    const PageFlags flags = PageFlags::Uncached |
                            (access == Access::ReadWrite ? PageFlags::Write : PageFlags::None);
    for (uint64_t off = 0; off < bytes; off += kPage) {
        uint64_t* pte = entry_in(root(), va + off, 0, true, true);
        if (!pte) return withdraw(false) ? Result::Denied : Result::Quarantined;
        if (*pte & kPresent) {
            withdraw(true);
            return Result::Quarantined;
        }
        *pte = (g_owned.physical + offset + off) | leaf_flags(flags, false);
        g_owned.installed += kPage;
    }
    smp::tlb_flush_local(va, bytes / kPage);
    if (!smp::tlb_shootdown_range_checked(va, bytes / kPage)) {
        withdraw(true);
        return Result::Quarantined;
    }
    if (!valid_locked(owner, offset, bytes, access, va))
        return withdraw(false) ? Result::Denied : Result::Quarantined;
    virtual_base = va;
    return Result::Ok;
}

bool valid(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t va) {
    sync::ScopedLock guard(g_vm_lock);
    return valid_locked(owner, offset, bytes, access, va);
}

Result unmap(uint64_t owner, uint64_t offset, uint64_t bytes, Access access, uint64_t va) {
    sync::ScopedLock guard(g_vm_lock);
    if (!mapping_matches(owner, offset, bytes, access, va)) return Result::Denied;
    if (!valid_locked(owner, offset, bytes, access, va)) {
        g_owned.quarantined = true;
        return Result::Quarantined;
    }
    return withdraw(false) ? Result::Ok : Result::Quarantined;
}

bool release(uint64_t owner) {
    sync::ScopedLock guard(g_vm_lock);
    if (!owner_matches(owner) || g_owned.va || g_owned.installed || g_owned.retired_count) return false;
    g_owned = {};
    return true;
}
} // namespace owned_mmio
#endif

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
    retire_pins(pml4); // no stale lease can bind to a recycled page-table root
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

int64_t space_copy(uint64_t* from, uint64_t* to, const proc::SharedMapping* maps, uint32_t count) {
    if (!from || !to || from == to || from == g_pml4 || to == g_pml4 ||
        count > proc::kMaxMappings || (count && !maps)) return proc::kErrBadArgument;
    // The caller holds the source mapping transaction and has already
    // retained a real mapping/File lease for each child's complete span.
    // Never blindly copy foreign frames based on a software PTE bit alone.
    uint64_t previous_end = proc::kUserMapBase;
    uint64_t shared_seen[proc::kMaxMappings]{};
    for (uint32_t i = 0; i < count; ++i) {
        const auto& m = maps[i];
        if (m.start < previous_end || m.start >= proc::kUserMapLimit || (m.start & (kPage - 1)) ||
            !m.size || (m.size & (kPage - 1)) || m.size > proc::kUserMapLimit - m.start ||
            !vfs::mapping_active(m.file)) return proc::kErrIo;
        previous_end = m.start + m.size;
    }
    // The source process is current and cannot destroy its address space
    // during fork; unmap does not reclaim intermediate tables. Keep the
    // per-leaf VMM lock during ordinary private frame lookup + copy.
    int64_t copied = 0;
    for (int i = 0; i < 256; ++i) {
        uint64_t* pdpt;
        {
            sync::ScopedLock guard(g_vm_lock);
            uint64_t e = from[i];
            if (!(e & kPresent)) continue;
            if ((e & (kUser | kWritable)) != (kUser | kWritable) || (e & (kHuge | kNoExecute)))
                        return proc::kErrIo;
            pdpt = table(e);
        }
        for (int j = 0; j < 512; ++j) {
            uint64_t* pd;
            {
                sync::ScopedLock guard(g_vm_lock);
                uint64_t e = pdpt[j];
                if (!(e & kPresent)) continue;
                if ((e & (kUser | kWritable)) != (kUser | kWritable) || (e & (kHuge | kNoExecute)))
                        return proc::kErrIo;
                pd = table(e);
            }
            for (int k = 0; k < 512; ++k) {
                uint64_t* pt;
                {
                    sync::ScopedLock guard(g_vm_lock);
                    uint64_t e = pd[k];
                    if (!(e & kPresent)) continue;
                    if ((e & (kUser | kWritable)) != (kUser | kWritable) || (e & (kHuge | kNoExecute)))
                        return proc::kErrIo;
                    pt = table(e);
                }
                for (int l = 0; l < 512; ++l) {
                    sync::ScopedLock guard(g_vm_lock);
                    uint64_t e = pt[l];
                    if (!(e & kPresent)) continue;
                    uint64_t virt = (uint64_t(i) << 39) | (uint64_t(j) << 30) | (uint64_t(k) << 21) | (uint64_t(l) << 12);
                    uint64_t phys = e & kAddress;
                    const bool foreign = (e & kForeign) != 0;
                    if (foreign) {
                        if (!(e & kUser) || (e & kGlobal) || (g_nx && !(e & kNoExecute)) ||
                            pmm::user_backing::tagged(phys)) return proc::kErrIo;
                        uint32_t mapped = 0;
                        for (; mapped < count; ++mapped) {
                            const auto& m = maps[mapped];
                            if (virt >= m.start && virt - m.start < m.size) break;
                        }
                        if (mapped == count || ++shared_seen[mapped] > maps[mapped].size / kPage)
                            return proc::kErrIo;
                        const uint32_t rights = vfs::flags(maps[mapped].file);
                        if (!(rights & vfs::kRead) || ((e & kWritable) && !(rights & vfs::kWrite)))
                            return proc::kErrIo;
                    } else {
                        // The disjoint device mapping area must not contain
                        // an unaccounted private PTE in a Shared owner span.
                        if (virt >= proc::kUserMapBase && virt < proc::kUserMapLimit) return proc::kErrIo;
                        if (!pmm::user_backing::mapped(phys)) return proc::kErrIo;
                        // Fork copies private backing; never inherits user pin leases.
                        void* page = pmm::user_backing::allocate();
                        if (!page) return proc::kErrNoMemory;
                        mem::copy(page, pmm::phys_to_virt(phys), kPage);
                        phys = pmm::virt_to_phys(page);
                    }
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
                    if (owned_physical(phys, kPage)) {
                        if (!foreign) pmm::free_page(pmm::phys_to_virt(phys));
                        return proc::kErrIo;
                    }
#endif
                    uint64_t* dst = entry_in(to, virt, 0, true, true);
                    if (!dst || (*dst & kPresent) || (!foreign && !pmm::user_backing::adopt(phys))) {
                        if (!foreign) pmm::free_page(pmm::phys_to_virt(phys));
                        return dst ? proc::kErrIo : proc::kErrNoMemory;
                    }
                    *dst = phys | (e & ~kAddress);
                    if (!foreign) ++copied;
                }
            }
        }
    }
    for (uint32_t i = 0; i < count; ++i)
        if (shared_seen[i] != maps[i].size / kPage) return proc::kErrIo;
    return copied;
}

bool space_map(uint64_t* pml4, uint64_t virt, uint64_t phys, PageFlags flags) {
    if (!pml4 || pml4 == g_pml4 || virt >= proc::kUserEnd ||
        (virt & (kPage - 1)) || (phys & ~kAddress)) return false;
    sync::ScopedLock vm_guard(g_vm_lock);
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (owned_physical(phys, kPage)) return false;
#endif
    uint64_t* pte = entry_in(pml4, virt, 0, true, true);
    if (!pte || (*pte & kPresent)) return false;
    if (has(flags, PageFlags::Shared)) {
        // Shared object/device mappings must not alias a private tagged frame.
        if (pmm::user_backing::tagged(phys)) return false;
    } else if (!pmm::user_backing::adopt(phys)) {
        return false; // a fresh native private frame transfers its owner once
    }
    *pte = phys | leaf_flags(flags | PageFlags::User, false);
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
    invalidate_user_checked(virt, 1, "vmm: private user unmap TLB acknowledgement failed");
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
        // Owner-drop callbacks can return unpinned frames immediately. A
        // timeout MUST NOT let a stale TLB alias survive physical reuse.
        // Until the complete checked acknowledgement, backing still has
        // its mapping owner even if the PTE has been cleared.
        invalidate_user_checked(start, n, "vmm: user unmap range TLB acknowledgement failed");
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
    constexpr uint32_t permission_flags = uint32_t(PageFlags::Write) |
        uint32_t(PageFlags::Execute) | uint32_t(PageFlags::User);
    // Protection may change access only, never the native mapping's owner
    // or cache provenance. Shared/cache flag conversion would break the
    // private owner-drop contract (and could create an invalid cache alias).
    if (!pml4 || pml4 == g_pml4 || virt >= proc::kUserEnd ||
        (uint32_t(flags) & ~permission_flags)) return false;
    {
        sync::ScopedLock vm_guard(g_vm_lock);
        uint64_t* pte = entry_in(pml4, virt & ~(kPage - 1), 0, false);
        // Shared pages keep their original rights; private pages retain WB
        // cache and their real tagged mapping owner across protection changes.
        if (!pte || !(*pte & kPresent) || !(*pte & kUser) ||
            (*pte & (kForeign | kWriteThrough | kCacheDisable | kPat4K | kGlobal)) ||
            !pmm::user_backing::mapped(*pte & kAddress)) return false;
        *pte = (*pte & kAddress) | leaf_flags(flags | PageFlags::User, false);
    }
    invalidate_user_checked(virt, 1, "vmm: user protection TLB acknowledgement failed");
    return true;
}

void space_add_flags(uint64_t* pml4, uint64_t virt, PageFlags flags) {
    sync::ScopedLock vm_guard(g_vm_lock);
    if (module_image_va(virt)) return;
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

namespace neko::user_pin {
namespace {
using namespace neko::vmm;

// An interrupt handler may be executing over an unrelated userspace thread.
// Its interrupted process is NOT the caller. IF-off alone is not proof of
// IRQ context (the native test/ordinary trusted thread locks also clear IF).
bool interrupt_context() {
    return !smp::g_percpu_ready || exc::state()->irq_depth != 0;
}

Result copy_current(const void* consumer, Lease lease, uint64_t offset,
                    const void* buffer, uint32_t bytes, bool write) {
    // These are trusted kernel buffers, never a user VA or arbitrary PFN.
    uint64_t ptr = reinterpret_cast<uint64_t>(buffer);
    if (!buffer || ptr < 0xffff800000000000ull || !bytes || bytes > kMaxCopyBytes ||
        bytes - 1 > ~uint64_t(0) - ptr) return Result::Invalid;
    if (interrupt_context()) return Result::Denied;
    auto* process = proc::current();
    if (!process) return Result::Denied;
    sync::ScopedLock process_guard(process->lock);
    sync::ScopedLock vm_guard(g_vm_lock);
    auto* pin = find_pin(consumer, lease);
    auto result = check_pin_owner(pin, process);
    if (result != Result::Ok) return result;
    if (write && pin->access != Access::ReadWrite) return Result::Denied;
    uint64_t total = uint64_t(pin->pages) * pmm::kPageSize;
    if (offset > total || bytes > total - offset) return Result::Invalid;
    // A new CPU write is not an in-flight DMA completion. It must still
    // target the same currently writable private mapping, never bypass a
    // later mprotect/unmap or mutate a newly reused virtual address.
    if (write) {
        uint64_t first = offset / pmm::kPageSize;
        uint64_t last = (offset + bytes - 1) / pmm::kPageSize;
        for (uint64_t i = first; i <= last; ++i) {
            uint64_t physical = 0;
            if (private_user_frame(pin->origin, pin->address + i * pmm::kPageSize,
                                   Access::ReadWrite, physical) != Result::Ok ||
                physical != pin_frames(pin)[i]) return Result::Denied;
        }
    }
    auto* data = static_cast<const uint8_t*>(buffer);
    while (bytes) {
        uint64_t index = offset / pmm::kPageSize;
        uint64_t off = offset % pmm::kPageSize;
        uint32_t part = pmm::kPageSize - off;
        if (part > bytes) part = bytes;
        // Only dereference the actual retained native backing, from a lease
        // whose identity and access were just validated under the lock.
        auto* backing = static_cast<uint8_t*>(pmm::phys_to_virt(pin_frames(pin)[index])) + off;
        if (write) mem::copy(backing, data, part);
        else mem::copy(const_cast<uint8_t*>(data), backing, part);
        offset += part; data += part; bytes -= part;
    }
    return Result::Ok;
}
} // namespace

bool consumer_records_idle(const void* consumer) {
    if (!consumer || !g_ready || interrupt_context()) return false;
    sync::ScopedLock vm_guard(g_vm_lock);
    // An origin-null lease still owns the backing until exact release.
    // Only consumer identity is compared, never the cookie's contents.
    for (const auto* p = g_pins; p; p = p->next)
        if (p->consumer == consumer) return false;
    return true;
}

Result acquire_current(const void* consumer, uint64_t address, uint32_t pages,
                       Access access, Lease& out) {
    if (!consumer || out.id || !address || (address & (pmm::kPageSize - 1)) || !pages ||
        pages > kMaxLeasePages || (access != Access::Read && access != Access::ReadWrite) ||
        address >= proc::kUserEnd || uint64_t(pages) * pmm::kPageSize > proc::kUserEnd - address)
        return Result::Invalid;
    if (interrupt_context()) return Result::Denied;
    auto* process = proc::current();
    if (!process) return Result::Denied;
    // Allocate metadata before taking the process/VMM locks, since the
    // heap may grow via VMM. No sleeping or allocation in the transaction.
    auto* record = static_cast<PinRecord*>(heap::alloc_zeroed(sizeof(PinRecord) + uint64_t(pages) * sizeof(uint64_t)));
    if (!record) return Result::NoMemory;
    Result result = Result::Limit;
    uint32_t acquired = 0;
    {
        sync::ScopedLock process_guard(process->lock);
        sync::ScopedLock vm_guard(g_vm_lock);
        uint32_t used = 0;
        for (auto* p = g_pins; p; p = p->next)
            if (p->origin == process->pml4) used += p->pages;
        if (!process->pml4 || process->pml4 == g_pml4) result = Result::Denied;
        else if (g_next_pin_id && g_pinned_pages <= kMaxGlobalPages - pages &&
                 used <= kMaxProcessPages - pages) {
            while (acquired < pages) {
                uint64_t physical = 0;
                result = private_user_frame(process->pml4, address + uint64_t(acquired) * pmm::kPageSize,
                                            access, physical);
                if (result != Result::Ok) break;
                if (!pmm::user_backing::retain(physical)) { result = Result::Limit; break; }
                pin_frames(record)[acquired++] = physical;
            }
            if (acquired == pages) {
                record->consumer = consumer;
                record->id = g_next_pin_id++;
                record->address = address;
                record->origin = process->pml4;
                record->pid = process->pid;
                record->pages = pages;
                record->access = access;
                record->next = g_pins;
                g_pins = record;
                g_pinned_pages += pages;
                out.id = record->id;
                return Result::Ok;
            }
            // All-or-nothing, including permission failure on a later page.
            while (acquired) drop_pin(pin_frames(record)[--acquired]);
        }
    }
    heap::free(record);
    return result;
}

Result inspect_current(const void* consumer, Lease lease, Info& out) {
    if (interrupt_context()) return Result::Denied;
    auto* process = proc::current();
    if (!process) return Result::Denied;
    sync::ScopedLock process_guard(process->lock);
    sync::ScopedLock vm_guard(g_vm_lock);
    auto* pin = find_pin(consumer, lease);
    auto result = check_pin_owner(pin, process);
    if (result == Result::Ok) pin_info(pin, out);
    return result;
}

Result inspect_lifetime(const void* consumer, Lease lease, Info& out) {
    if (interrupt_context()) return Result::Denied;
    sync::ScopedLock vm_guard(g_vm_lock);
    auto* pin = find_pin(consumer, lease);
    if (!pin) return Result::Stale;
    pin_info(pin, out);
    return Result::Ok;
}

Result copy_from_current(const void* consumer, Lease lease, uint64_t offset,
                         void* kernel_dst, uint32_t bytes) {
    return copy_current(consumer, lease, offset, kernel_dst, bytes, false);
}

Result copy_to_current(const void* consumer, Lease lease, uint64_t offset,
                       const void* kernel_src, uint32_t bytes) {
    return copy_current(consumer, lease, offset, kernel_src, bytes, true);
}

Result release(const void* consumer, Lease& lease, ReleaseInfo* out) {
    if (interrupt_context()) return Result::Denied;
    if (out) *out = {};
    PinRecord* record = nullptr;
    uint32_t returned = 0;
    {
        sync::ScopedLock vm_guard(g_vm_lock);
        auto** link = &g_pins;
        while (*link && ((*link)->id != lease.id || (*link)->consumer != consumer))
            link = &(*link)->next;
        if (!consumer || !lease.id || !*link) return Result::Stale;
        record = *link;
        *link = record->next;
        g_pinned_pages -= record->pages;
        for (uint32_t i = 0; i < record->pages; ++i)
            if (drop_pin(pin_frames(record)[i])) ++returned;
        lease.id = 0;
    }
    heap::free(record); // no heap growth/lock while holding VMM
    if (out) out->returned_pages = returned;
    return Result::Ok;
}
} // namespace neko::user_pin
