// Kernel-only anonymous positioned byte stores for the pinned RM Linux
// temporary-file ABI. The existing memfd/shm VFS objects are user-mappable,
// lazy/fixed-size objects and don't implement atomic fallocate semantics.
// This private service owns ordinary zeroed PMM frames, never tagged user
// RAM and never GPU-visible memory. No node, descriptor, disk path or mapping.
#include <neko/runtime.hpp>
#include <neko/process.hpp>
#include <neko/sched.hpp>
#include <neko/firmware_boot.hpp>
#include "port.h"
#include "temp_file_os.h"

using namespace neko;
namespace {
constexpr uint64_t kPage = pmm::kPageSize;
constexpr uint32_t kMaxPages = NEKO_NV_TEMP_MAX_BYTES / kPage;
constexpr uint32_t kGroupPages = 1024, kGroups = kMaxPages / kGroupPages;
static_assert(kPage == 4096 && kMaxPages % kGroupPages == 0);
constexpr uintptr_t kHandleTag = 0x4e56000000000000ull, kHandleMask = 0x0000ffffffffffffull;
constexpr uintptr_t kPending = 1; // only transient native aligned frame entries, under store mutex
struct Group { uintptr_t page[kGroupPages]; };
struct TempFile {
    uintptr_t token;
    uint64_t size;
    uint32_t pages;
    Group* groups[kGroups];
};
TempFile* files[NEKO_NV_TEMP_MAX_FILES]{};
sync::Mutex store_lock{}, check_lock{};
uint64_t next_id = 1;
uint32_t allocated_pages = 0;
bool accepting = false;

bool thread_context() { return neko_nv_can_sleep() && !exc::state()->irq_depth; }
bool kernel_range(const void* buffer, uint64_t size) {
    if (!size) return true;
    const auto addr = reinterpret_cast<uintptr_t>(buffer);
    return addr >= 0xffff800000000000ull && size - 1 <= ~uintptr_t(0) - addr;
}
uint32_t page_budget() {
    const uint64_t fraction = pmm::total_pages() / 4;
    return uint32_t(fraction < kMaxPages ? fraction : kMaxPages);
}
bool reserve_headroom() {
    // Best-effort additional RAM floor; PMM allocation is authoritative in
    // the presence of other consumers. Absolute service quota is serialized.
    const uint64_t fraction = pmm::total_pages() / 16;
    const uint64_t floor = fraction < 16384 ? fraction : 16384;
    return pmm::free_pages() > floor;
}
TempFile* find(void* handle) {
    const auto id = reinterpret_cast<uintptr_t>(handle);
    if ((id & ~kHandleMask) != kHandleTag || !(id & kHandleMask)) return nullptr;
    for (auto* file : files) if (file && file->token == id) return file;
    return nullptr;
}
uintptr_t* entry(TempFile& file, uint32_t index) {
    auto* group = file.groups[index / kGroupPages];
    return group ? &group->page[index % kGroupPages] : nullptr;
}
void erase_page(uintptr_t page) {
    auto* frame = reinterpret_cast<void*>(page & ~kPending);
    mem::set(frame, 0, kPage); // do not leave temporary framebuffer data in released pages
    pmm::free_page(frame);
}
void discard(TempFile* file) {
    if (!file) return;
    uint32_t seen = 0;
    for (auto* group : file->groups) if (group) {
        for (auto page : group->page) if (page) {
            if (page & kPending) panic("nvidia: temporary file pending frame escaped transaction");
            erase_page(page);
            ++seen;
        }
        heap::free(group);
    }
    if (seen != file->pages || seen > allocated_pages) panic("nvidia: temporary file backing ownership mismatch");
    allocated_pages -= seen;
    heap::free(file);
}

// All-or-nothing reserve for a contiguous range of logical file pages.
// Existing bytes are never touched. Each newly acquired frame is marked
// pending under the mutex, committed only after the whole range succeeds.
// Unallocated gap pages remain sparse and read as zeros. No user access path.
// fail_after is a local integration-only fault-injection parameter; real
// vendor calls always use the default, never alter allocator behavior.
int reserve(TempFile& file, uint32_t first, uint32_t end, uint32_t fail_after = ~uint32_t(0),
            uint32_t* observed_made = nullptr) {
    if (observed_made) *observed_made = 0;
    if (first > end || end > kMaxPages) return NEKO_NV_TEMP_INVALID;
    uint32_t missing = 0;
    for (uint32_t i = first; i < end; ++i) {
        const auto* p = entry(file, i);
        if (!p || !*p) ++missing;
    }
    if (!missing) return NEKO_NV_TEMP_OK;
    const uint32_t budget = page_budget();
    if (allocated_pages > budget || missing > budget - allocated_pages) return NEKO_NV_TEMP_LIMIT;
    bool fresh_group[kGroups]{};
    uint32_t made = 0;
    int status = NEKO_NV_TEMP_OK;
    for (uint32_t i = first; i < end; ++i) {
        const uint32_t gi = i / kGroupPages;
        if (!file.groups[gi]) {
            file.groups[gi] = static_cast<Group*>(heap::alloc_zeroed(sizeof(Group)));
            if (!file.groups[gi]) { status = NEKO_NV_TEMP_NO_MEMORY; break; }
            fresh_group[gi] = true;
        }
        uintptr_t& p = file.groups[gi]->page[i % kGroupPages];
        if (p) continue;
        if (made == fail_after || !reserve_headroom()) { status = NEKO_NV_TEMP_NO_MEMORY; break; }
        void* page = pmm::alloc_page();
        if (!page) { status = NEKO_NV_TEMP_NO_MEMORY; break; }
        p = reinterpret_cast<uintptr_t>(page) | kPending;
        ++made;
    }
    for (uint32_t i = first; i < end; ++i) {
        auto* p = entry(file, i);
        if (!p || !(*p & kPending)) continue;
        if (status == NEKO_NV_TEMP_OK) *p &= ~kPending;
        else { erase_page(*p); *p = 0; }
    }
    if (observed_made) *observed_made = made;
    if (status == NEKO_NV_TEMP_OK) {
        if (made != missing) panic("nvidia: temporary file reserve count mismatch");
        file.pages += made;
        allocated_pages += made;
    } else {
        for (uint32_t i = 0; i < kGroups; ++i) if (fresh_group[i]) {
            heap::free(file.groups[i]);
            file.groups[i] = nullptr;
        }
    }
    return status;
}
uint32_t live_count() {
    uint32_t count = 0;
    for (auto* file : files) if (file) ++count;
    return count;
}
int transfer(void* handle, const void* buffer, uint64_t size, uint64_t offset, bool write) {
    if (!thread_context()) return NEKO_NV_TEMP_CONTEXT;
    if (!kernel_range(buffer, size) || offset > NEKO_NV_TEMP_MAX_BYTES || size > NEKO_NV_TEMP_MAX_BYTES - offset)
        return NEKO_NV_TEMP_INVALID;
    sync::MutexGuard guard(store_lock);
    auto* file = find(handle);
    if (!file) return NEKO_NV_TEMP_HANDLE;
    if (!accepting) return NEKO_NV_TEMP_NOT_READY;
    if (!size) return NEKO_NV_TEMP_OK; // no growth or output for zero bytes
    const uint64_t end = offset + size;
    if (!write && end > file->size) return NEKO_NV_TEMP_EOF; // full-count read, no partial copy
    if (write) {
        const uint32_t first = uint32_t(offset / kPage), last = uint32_t((end - 1) / kPage + 1);
        const int status = reserve(*file, first, last);
        if (status != NEKO_NV_TEMP_OK) return status; // size and prior bytes unchanged
    }
    auto* data = static_cast<const uint8_t*>(buffer);
    uint64_t cur = offset, remaining = size;
    while (remaining) {
        const auto* p = entry(*file, uint32_t(cur / kPage));
        const uint64_t in_page = cur % kPage;
        uint64_t bytes = kPage - in_page;
        if (bytes > remaining) bytes = remaining;
        if (p && *p) {
            auto* backing = reinterpret_cast<uint8_t*>(*p) + in_page;
            if (write) mem::copy(backing, data, bytes);
            else mem::copy(const_cast<uint8_t*>(data), backing, bytes);
        } else {
            if (write) panic("nvidia: temporary file unreserved write");
            mem::set(const_cast<uint8_t*>(data), 0, bytes);
        }
        data += bytes; cur += bytes; remaining -= bytes;
    }
    if (write && end > file->size) file->size = end;
    return NEKO_NV_TEMP_OK;
}
// Explicit failure fixture, not a production fault hook. Exercise actual
// first PMM allocation and partial transaction rollback across 2 groups.
bool rollback_check() {
    sync::MutexGuard guard(store_lock);
    if (!accepting || live_count() || allocated_pages) return false;
    auto* file = static_cast<TempFile*>(heap::alloc_zeroed(sizeof(TempFile)));
    if (!file) return false;
    // Keep real old data while simulating one later allocation failure.
    if (reserve(*file, 0, 1) != NEKO_NV_TEMP_OK) { discard(file); return false; }
    file->size = kPage;
    auto* original = reinterpret_cast<uint8_t*>(*entry(*file, 0));
    original[0] = 0x9d;
    uint32_t made = 0;
    const int result = reserve(*file, kGroupPages - 1, kGroupPages + 1, 1, &made);
    bool clean = result == NEKO_NV_TEMP_NO_MEMORY && made == 1 && file->size == kPage && file->pages == 1 &&
        allocated_pages == 1 && original[0] == 0x9d && !*entry(*file, kGroupPages - 1);
    for (uint32_t i = 1; i < kGroups; ++i) clean &= file->groups[i] == nullptr;
    discard(file);
    return clean;
}
}

extern "C" int neko_nv_temp_files_start() {
    if (!thread_context()) return 0;
    sync::MutexGuard guard(store_lock);
    if (accepting || live_count() || allocated_pages || !next_id || next_id > kHandleMask) return 0;
    accepting = true;
    return 1;
}
extern "C" int neko_nv_temp_files_stop() {
    if (!thread_context()) return 0;
    sync::MutexGuard guard(store_lock);
    accepting = false;
    return !live_count() && !allocated_pages;
}
extern "C" int neko_nv_temp_allocate(void** out, uint64_t size) {
    if (!kernel_range(out, sizeof(*out)) || (reinterpret_cast<uintptr_t>(out) & (alignof(void*) - 1)))
        return NEKO_NV_TEMP_INVALID;
    *out = nullptr;
    if (!thread_context()) return NEKO_NV_TEMP_CONTEXT;
    if (size > NEKO_NV_TEMP_MAX_BYTES) return NEKO_NV_TEMP_LIMIT;
    sync::MutexGuard guard(store_lock);
    if (!accepting) return NEKO_NV_TEMP_NOT_READY;
    if (!next_id || next_id > kHandleMask) return NEKO_NV_TEMP_LIMIT;
    uint32_t slot = 0;
    for (; slot < NEKO_NV_TEMP_MAX_FILES && files[slot]; ++slot) {}
    if (slot == NEKO_NV_TEMP_MAX_FILES) return NEKO_NV_TEMP_LIMIT;
    auto* file = static_cast<TempFile*>(heap::alloc_zeroed(sizeof(TempFile)));
    if (!file) return NEKO_NV_TEMP_NO_MEMORY;
    const int status = reserve(*file, 0, uint32_t((size + kPage - 1) / kPage));
    if (status != NEKO_NV_TEMP_OK) { discard(file); return status; }
    // Fallocate reserves actual pages and sets exact, nonrounded logical size.
    file->size = size;
    file->token = kHandleTag | next_id++;
    files[slot] = file;
    *out = reinterpret_cast<void*>(file->token);
    return NEKO_NV_TEMP_OK;
}
extern "C" int neko_nv_temp_read(void* handle, void* buffer, uint64_t size, uint64_t offset) {
    return transfer(handle, buffer, size, offset, false);
}
extern "C" int neko_nv_temp_write(void* handle, const void* buffer, uint64_t size, uint64_t offset) {
    return transfer(handle, buffer, size, offset, true);
}
extern "C" int neko_nv_temp_close(void* handle) {
    if (!thread_context()) return NEKO_NV_TEMP_CONTEXT;
    sync::MutexGuard guard(store_lock);
    auto* file = find(handle);
    if (!file) return NEKO_NV_TEMP_HANDLE;
    // Removal shares the sleeping mutex with all positioned I/O. A stale
    // handle cannot acquire a later object even if metadata addresses recur.
    for (auto& slot : files) if (slot == file) { slot = nullptr; break; }
    discard(file);
    return NEKO_NV_TEMP_OK;
}
extern "C" uint64_t neko_nv_temp_max_user_va() {
    // Linux TASK_SIZE is the exclusive upper user-VA bound, not a mapping.
    static_assert(proc::kUserEnd == 0x0000800000000000ull);
    return proc::kUserEnd;
}
extern "C" int neko_nv_temp_files_check() {
    if (!thread_context() || !sysinfo::integration_test_requested()) return 0;
    sync::MutexGuard test(check_lock);
    if (!rollback_check()) return 0;
    void* over_budget = nullptr;
    if (neko_nv_temp_allocate(&over_budget, (uint64_t(page_budget()) + 1) * kPage) != NEKO_NV_TEMP_LIMIT || over_budget) {
        if (over_budget) neko_nv_temp_close(over_budget);
        return 0;
    }
    {
        cpu::InterruptGuard atomic;
        void* unexpected = nullptr;
        if (neko_nv_temp_allocate(&unexpected, 0) != NEKO_NV_TEMP_CONTEXT || unexpected) return 0;
    }
    const bool abi = neko_nv_temp_abi_check();
    bool clean;
    {
        sync::MutexGuard store(store_lock);
        clean = abi && accepting && !live_count() && !allocated_pages;
    }
    if (clean) term::write("[nvidia] anonymous RAM temporary file reserve/positioned I/O/retire passed; native user VA bound verified; no GPU suspend backing enabled\n");
    return clean;
}

extern "C" int neko_nv_temp_files_restart_check() {
    // Called only before control-device publication, never from an ioctl.
    if (!thread_context() || !sysinfo::integration_test_requested()) return 0;
    sync::MutexGuard test(check_lock);
    {
        sync::MutexGuard guard(store_lock);
        if (!accepting || live_count() || allocated_pages) return 0;
    }
    void* live = nullptr;
    if (neko_nv_temp_allocate(&live, 2 * kPage + 7) != NEKO_NV_TEMP_OK || !live) return 0;
    bool ok;
    {
        sync::MutexGuard guard(store_lock);
        auto* f = find(live);
        // Not merely a zero-filled logical size: the real preflight reserved
        // all three physical frames before the first byte was written.
        ok = f && f->size == 2 * kPage + 7 && f->pages == 3 && allocated_pages == 3;
        if (ok) for (uint32_t i = 0; i < 3; ++i) {
            const auto* p = entry(*f, i);
            ok &= p && *p && !(*p & kPending);
        }
    }
    ok &= neko_nv_temp_files_stop() == 0; // an outstanding file owner prevents a successful stop
    void* rejected = nullptr;
    ok &= neko_nv_temp_allocate(&rejected, 0) == NEKO_NV_TEMP_NOT_READY && !rejected;
    if (rejected) neko_nv_temp_close(rejected);
    uint8_t value = 0;
    ok &= neko_nv_temp_write(live, &value, 1, 0) == NEKO_NV_TEMP_NOT_READY;
    ok &= neko_nv_temp_read(live, &value, 1, 0) == NEKO_NV_TEMP_NOT_READY;
    ok &= neko_nv_temp_files_start() == 0; // can't re-open while a closed-admission owner survives
    ok &= neko_nv_temp_close(live) == NEKO_NV_TEMP_OK; // owner cleanup remains allowed
    ok &= neko_nv_temp_files_stop() == 1;
    if (!neko_nv_temp_files_start()) return 0;
    void* replacement = nullptr;
    ok &= neko_nv_temp_allocate(&replacement, 1) == NEKO_NV_TEMP_OK && replacement && replacement != live;
    ok &= neko_nv_temp_read(live, &value, 1, 0) == NEKO_NV_TEMP_HANDLE;
    if (replacement) ok &= neko_nv_temp_close(replacement) == NEKO_NV_TEMP_OK;
    {
        sync::MutexGuard guard(store_lock);
        ok &= accepting && !live_count() && !allocated_pages;
    }
    if (ok) term::write("[nvidia] anonymous temporary file preallocation and owner-close/restart passed\n");
    return ok;
}
