// Memory management: raw helpers, the kernel heap and the physical page allocator.
#pragma once

#include <neko/types.hpp>

namespace neko::mem {

inline void set(void* dst, uint8_t value, size_t n) { __builtin_memset(dst, value, n); }
inline void copy(void* dst, const void* src, size_t n) { __builtin_memcpy(dst, src, n); }
inline void move(void* dst, const void* src, size_t n) { __builtin_memmove(dst, src, n); }
inline int32_t compare(const void* a, const void* b, size_t n) { return __builtin_memcmp(a, b, n); }

constexpr size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }
constexpr size_t align_down(size_t v, size_t a) { return v & ~(a - 1); }

}  // namespace neko::mem

// ---------------------------------------------------------------------------
// Kernel heap: first-fit free list with splitting and coalescing (core/heap.cpp).
// On x86_64 it lives in its own virtual range and grows on demand through the VMM.
// Not thread-safe yet (single core, no preemption) — see ROADMAP phase 4.
namespace neko::heap {

constexpr size_t kAlignment = 16;

void add_region(void* base, size_t size);  // hand a block of memory to the heap

// Called when no free block is large enough; returns true after add_region()-ing at least `min_bytes`.
using Grower = bool (*)(size_t min_bytes);
void set_grower(Grower grower);

void* alloc(size_t size);
void* alloc_zeroed(size_t size);
void* realloc(void* block, size_t new_size);
void free(void* block);

size_t used_bytes();
size_t free_bytes();
size_t total_bytes();
size_t block_count();
bool check();  // validates every header; false on corruption

}  // namespace neko::heap

// ---------------------------------------------------------------------------
// Physical memory: buddy allocator over 4 KiB frames (core/pmm.cpp).
// Blocks of 2^order frames (order 0…10, 4 KiB…4 MiB) are physically contiguous and
// naturally aligned; freed buddies merge back. Pointers are virtual (HHDM) addresses.
namespace neko::pmm {

constexpr size_t kPageSize = 4096;
constexpr uint32_t kMaxOrder = 10;

void init(uint64_t hhdm_offset);
void add_region(void* virt_base, size_t size);  // usable RAM, any alignment

void* alloc_page();  // zero-filled, nullptr when out of memory
void free_page(void* page); // tagged private-user owner drop defers reuse until its last lease

void* alloc_order(uint32_t order);  // 2^order contiguous, aligned, zero-filled frames
// CPU physical placement only: the entire natural buddy extent must lie
// below the exclusive 4GiB limit. Same PMM ownership/free_order contract;
// never an IOVA, static bus translation, DMA authorization or fallback.
constexpr uint64_t kLowRamLimit = 1ull << 32;
void* alloc_order_below_4g(uint32_t order);
struct LowRamStats {
    uint64_t total_below, free_below, total_above, free_above; // actual usable pages
};
bool low_ram_stats(LowRamStats& out);
// Private integration-only index audit and real alloc/split/free lifecycle.
bool diagnostic_low_ram();
void free_order(void* block, uint32_t order);
void* alloc_contiguous(uint64_t pages);  // rounded up to a power of two
void free_contiguous(void* block, uint64_t pages);

uint64_t free_pages();
uint64_t total_pages();
uint64_t free_blocks(uint32_t order);  // statistics per order
uint32_t largest_free_order();         // -1u when empty

uint64_t virt_to_phys(const void* virt);
void* phys_to_virt(uint64_t phys);

}  // namespace neko::pmm

// ---------------------------------------------------------------------------
// Virtual memory (arch/x86_64/vmm.cpp): the kernel's own 4-level page tables.
//
//   0xffff800000000000  HHDM: all RAM, NX            (same offset as Limine)
//   0xffffc00000000000  kernel heap, grows upwards
//   0xffffd00000000000  free for VirtualMemory.Map (tests, drivers); 0xffffd80000000000: virtio-gpu buffers
//   0xffffd90000000000  NVIDIA kernel mappings of scattered pages (1 TiB)
//   0xffffda0000000000  lifetime-scoped read-only MMIO probes (1 TiB)
//   0xffffdb0000000000  private owned-device UC mapping arena (1 TiB, fixture builds only)
//   0xffffe00000000000  kernel stacks, each below an unmapped guard page
//   0xffffffff80000000  kernel image: .text RX, .rodata R, .data/.bss RW (NX)
//   0xffffffffa0000000  signed .drv modules (sized at link time, guard page after each image)
namespace neko::vmm {

enum class PageFlags : uint32_t {
    None = 0,            // read-only, not executable
    Write = 1,
    Execute = 2,
    User = 4,
    Uncached = 8,        // MMIO
    WriteCombining = 16, // framebuffers
    Shared = 32,         // user pages whose frame belongs to someone else (shared memory, a framebuffer):
                         // space_destroy / unmap leave the frame alone
};
NEKO_ENUM_OPERATORS(PageFlags)

constexpr uint64_t kHeapBase = 0xffffc00000000000ull;
constexpr uint64_t kFreeBase = 0xffffd00000000000ull;
constexpr uint64_t kStackBase = 0xffffe00000000000ull;

bool ready();
bool map(uint64_t virt, uint64_t phys, PageFlags flags);  // 4 KiB page; false if already mapped
bool unmap(uint64_t virt);                                 // does not free the frame
bool protect(uint64_t virt, PageFlags flags);
uint64_t translate(uint64_t virt);                         // physical address or ~0 when unmapped

// Maps fresh frames for [virt, virt + size) — returns false when out of memory.
bool map_fresh(uint64_t virt, size_t size, PageFlags flags);

// Makes [phys, phys + size) reachable at HHDM + phys as uncached memory and returns that address.
void* map_mmio(uint64_t phys, size_t size);

// Native CPU-only NVIDIA scatter RAM. Exclusive formerly module-managed
// virtual arena; no ordinary map/unmap/protect entry may manipulate it.
// No raw physical address input or adapter/IOVA/device access grant.
namespace nvidia_ram {
constexpr uint64_t kBase = 0xffffd90000000000ull;
constexpr uint64_t kEnd  = 0xffffda0000000000ull;
constexpr uint32_t kMaxPages = 65536; // bounded map/retire transaction
struct Lease { uint64_t id = 0, base = 0; uint32_t pages = 0; };
enum class Result : uint8_t { Ok, Invalid, NoMemory, Limit, Stale, Quarantined };
// Stable trusted kernel consumer identity, not a process, user capability or
// device owner. Consumer must outlive leases. The service picks the VA and
// allocates actual zeroed PMM order-0 WB frames itself; no caller-supplied PFN.
// Acquire/release require thread or initial boot context, not an ISR.
Result acquire(const void* consumer, uint32_t pages, Lease& out);
// Same native lease/strict retirement, but every actual CPU backing page
// is allocated wholly below 4GiB. No DMA or GPU bus-address implication.
Result acquire_below_4g(const void* consumer, uint32_t pages, Lease& out);
// CPU physical metadata only from the exact live owner's lease/index. No
// authorization to access a device, import arbitrary pages or issue DMA.
Result physical(const void* consumer, Lease lease, uint32_t index, uint64_t& out);
// Requires consumer quiescence. Only successful local + checked all-CPU TLB
// retirement returns data/table frames to PMM and clears lease. Uncertain
// ownership/acknowledgment quarantines backing and never returns it as free.
Result release(const void* consumer, Lease& lease);
// Read-only registered-owner snapshot, including quarantined records. The
// trusted consumer must serialize its own admissions and complete releases;
// an empty list alone does not prove no in-flight acquisition or callback.
// No physical/virtual address or other consumer's record is exposed.
bool consumer_records_idle(const void* consumer);
// Integration-only actual native partial-map rollback; no TLB ack injection.
bool diagnostic_rollback();
} // namespace nvidia_ram

// Read-only, supervisor, NX, strong-UC MMIO probe mappings. Caller must prove
// that phys is a unique device MMIO aperture, not RAM, and retain the lifetime.
// Reject physical pages already mapped in HHDM (including framebuffer/other drivers).
// The virtual range is reserved for these monotonic, non-reused aliases.
constexpr uint64_t kIoProbeBase = 0xffffda0000000000ull;
constexpr uint64_t kIoProbeEnd  = 0xffffdb0000000000ull;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
// Reserved exclusive VAs in the isolated device-owner profile. No public
// map/unmap entry for this range; the native private service owns it.
constexpr uint64_t kOwnedMmioBase = 0xffffdb0000000000ull;
constexpr uint64_t kOwnedMmioEnd  = 0xffffdc0000000000ull;
#endif
bool map_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes);
bool is_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes);
// false => ownership and VA must remain quarantined; no page-table reclamation
// without complete remote TLB acknowledgment.
bool unmap_io_probe_ro(uint64_t virt, uint64_t phys, uint64_t bytes);

// A kernel stack of `size` bytes with an unmapped guard page below; returns the top (initial rsp).
uint64_t create_stack(size_t size);
bool is_stack_guard(uint64_t address);

// Statistics for the shell.
struct Stats {
    uint64_t table_pages;      // pages used by page tables
    uint64_t heap_mapped;      // bytes mapped for the heap
    uint64_t stacks;           // kernel stacks created
    uint64_t kernel_phys;      // physical base of the kernel image
    uint64_t text_bytes, rodata_bytes, data_bytes;
    bool nx;                   // EFER.NXE active
    bool write_combining;      // PAT programmed (framebuffer WC)
    bool global_pages;         // CR4.PGE: kernel mappings survive CR3 switches
};
Stats stats();

}  // namespace neko::vmm
