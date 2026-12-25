// CPU-only front end over the actual native private-user pin owner. The
// vendor OS_PAGE_ARRAY parameter is opaque in RM; a future native
// registration layer needs its own RM-client/adapter authority before it
// could consume these leases. No page address or DMA authority leaves here.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include <neko/user_pin.hpp>
#include <neko/firmware_boot.hpp>
#include "user_pages_os.h"

using namespace neko;
namespace {
static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(user_pin::kMaxLeasePages == NEKO_NV_USER_PIN_MAX_PAGES);
// A fixed bounded table avoids allocation while its short IRQ-safe lock is
// held. A cookie is never interpreted or dereferenced as a virtual address.
// Its noncanonical high tag also distinguishes it from native page pointers.
constexpr uint64_t kTokenTag = 0x8000000000000000ull;
// Bound the monotonic counter so the tagged value stays noncanonical
// under both 48-bit and 57-bit x86-64 virtual addressing. Never wrap.
constexpr uint64_t kTokenMax = (1ull << 48) - 1;
constexpr uint32_t kSlots = 128;
enum class State : uint8_t { Free, Acquiring, Live, Releasing };
struct Slot {
    uint64_t cookie;
    user_pin::Lease lease;
    uint32_t pages, flags;
    State state;
};
sync::SpinLock registry_lock{};
Slot slots[kSlots]{};
uint64_t next_id = 1;
bool fixture_active;
// Stable identity of this kernel consumer, not a process or caller token.
// Module lifetime must outlive all pins. Published module is not unloadable.
uint8_t consumer_identity;

bool sleepable_context() {
    if (!sched::running() || exc::state()->irq_depth) return false;
    cpu::InterruptGuard irq;
    return (irq.flags & (1u << 9)) != 0;
}
bool kernel_output(void **output) {
    const uint64_t p = reinterpret_cast<uint64_t>(output);
    // Pinned ABI provides a trusted kernel output slot, never a user buffer.
    // Rule out user, NULL, misaligned, overflow and unmapped destination.
    // Writability/ownership of the actual kernel slot is the caller contract.
    return p >= 0xffff800000000000ull && !(p & (alignof(void*) - 1)) &&
           p <= UINT64_MAX - (sizeof(void*) - 1) && vmm::translate(p) != ~uint64_t(0);
}
NekoNvUserPinResult convert(user_pin::Result result) {
    switch (result) {
        case user_pin::Result::Ok: return NEKO_NV_USER_PIN_OK;
        case user_pin::Result::Invalid: return NEKO_NV_USER_PIN_INVALID;
        case user_pin::Result::Denied: return NEKO_NV_USER_PIN_DENIED;
        case user_pin::Result::NotMapped: return NEKO_NV_USER_PIN_NOT_MAPPED;
        case user_pin::Result::Limit: return NEKO_NV_USER_PIN_LIMIT;
        case user_pin::Result::NoMemory: return NEKO_NV_USER_PIN_NO_MEMORY;
        case user_pin::Result::Stale:
        case user_pin::Result::Retired: return NEKO_NV_USER_PIN_STALE;
    }
    return NEKO_NV_USER_PIN_DENIED;
}
bool valid_count_flags(uint64_t pages, uint32_t flags) {
    return pages && pages <= NEKO_NV_USER_PIN_MAX_PAGES && flags <= 1;
}
bool records_idle_locked() {
    for (const auto& slot : slots)
        if (slot.state != State::Free || slot.cookie || slot.lease.id || slot.pages || slot.flags)
            return false;
    return true;
}
Slot *find_locked(uint64_t cookie) {
    if ((cookie & ~kTokenMax) != kTokenTag || cookie == kTokenTag) return nullptr;
    for (auto& slot : slots) if (slot.state != State::Free && slot.cookie == cookie) return &slot;
    return nullptr;
}
} // namespace

extern "C" NekoNvUserPinResult neko_nv_user_pages_lock(uint64_t address, uint64_t pages,
                                                       uint32_t flags, void **output) {
    if (!valid_count_flags(pages, flags) || !address || (address & (pmm::kPageSize - 1)) ||
        address >= proc::kUserEnd || pages * pmm::kPageSize > proc::kUserEnd - address)
        return NEKO_NV_USER_PIN_INVALID;
    // Linux upstream also rejects requests made in non-sleepable context.
    // Current process is genuine; IRQ must not identify an interrupted user.
    if (!sleepable_context() || !proc::fd_current()) return NEKO_NV_USER_PIN_CONTEXT;
    if (!kernel_output(output)) return NEKO_NV_USER_PIN_INVALID;
    Slot *record = nullptr;
    uint64_t cookie = 0;
    {
        sync::ScopedLock guard(registry_lock);
        if (!next_id || next_id > kTokenMax) return NEKO_NV_USER_PIN_LIMIT;
        for (auto& slot : slots) if (slot.state == State::Free) { record = &slot; break; }
        if (!record) return NEKO_NV_USER_PIN_LIMIT;
        cookie = kTokenTag | next_id++;
        *record = {cookie, {}, static_cast<uint32_t>(pages), flags, State::Acquiring};
    }
    // Never take another native VM/PMM/process lock under the module table
    // lock. The reserved Acquiring slot is immutable and not published.
    user_pin::Lease held{};
    const auto access = flags ? user_pin::Access::ReadWrite : user_pin::Access::Read;
    const auto result = user_pin::acquire_current(&consumer_identity, address,
                                                 static_cast<uint32_t>(pages), access, held);
    {
        sync::ScopedLock guard(registry_lock);
        // Acquire is explicitly all-or-nothing. A violation must never allow
        // detached backing to be reused or leave an unknown lease published.
        if (record->state != State::Acquiring || record->cookie != cookie ||
            ((result == user_pin::Result::Ok) != bool(held.id)))
            panic("nvidia: native user pin acquisition invariant");
        if (result == user_pin::Result::Ok) {
            record->lease = held;
            record->state = State::Live;
        } else *record = {};
    }
    if (result != user_pin::Result::Ok) return convert(result);
    *output = reinterpret_cast<void*>(cookie); // opaque ABI cookie, never dereference
    return NEKO_NV_USER_PIN_OK;
}

extern "C" NekoNvUserPinResult neko_nv_user_pages_unlock(uint64_t pages, void *token, uint32_t flags) {
    if (!valid_count_flags(pages, flags)) return NEKO_NV_USER_PIN_INVALID;
    if (!sleepable_context()) return NEKO_NV_USER_PIN_CONTEXT;
    const uint64_t cookie = reinterpret_cast<uint64_t>(token);
    Slot *record;
    user_pin::Lease held{};
    {
        sync::ScopedLock guard(registry_lock);
        record = find_locked(cookie);
        if (!record) return NEKO_NV_USER_PIN_STALE;
        if (record->state != State::Live) return NEKO_NV_USER_PIN_BUSY;
        if (record->pages != pages || record->flags != flags) return NEKO_NV_USER_PIN_INVALID;
        held = record->lease;
        record->state = State::Releasing;
    }
    // Actual CPU-only consumer teardown can run after original process
    // retires, from a trusted sleepable kernel thread holding this private
    // token. Never acquire pages for another process or guess a PFN. Future
    // device consumers must revoke access before reaching this API.
    const auto result = user_pin::release(&consumer_identity, held);
    {
        sync::ScopedLock guard(registry_lock);
        if (record->state != State::Releasing || record->cookie != cookie ||
            (result == user_pin::Result::Ok ? held.id != 0 : held.id != record->lease.id))
            panic("nvidia: native user pin release invariant");
        if (result == user_pin::Result::Ok) *record = {};
        else record->state = State::Live; // no forced free on failed release
    }
    return convert(result);
}

extern "C" int neko_nv_user_pages_inspect(void *token, uint32_t pages, uint32_t flags) {
    if (!sysinfo::integration_test_requested() || !sleepable_context() || !proc::fd_current()) return 0;
    user_pin::Lease held{};
    {
        sync::ScopedLock guard(registry_lock);
        const auto* record = find_locked(reinterpret_cast<uint64_t>(token));
        if (!record || record->state != State::Live || record->pages != pages || record->flags != flags) return 0;
        held = record->lease;
    }
    user_pin::Info info{};
    return !user_pin::consumer_records_idle(&consumer_identity) &&
           user_pin::inspect_current(&consumer_identity, held, info) == user_pin::Result::Ok &&
           info.pages == pages && info.address_space_alive &&
           info.access == (flags ? user_pin::Access::ReadWrite : user_pin::Access::Read);
}
extern "C" int neko_nv_user_pages_idle() {
    bool idle;
    {
        sync::ScopedLock guard(registry_lock);
        idle = !fixture_active && records_idle_locked();
    }
    // The current serialized initializer/dispatcher excludes concurrent
    // operations; neither snapshot is a general asynchronous drain proof.
    const bool native_idle = user_pin::consumer_records_idle(&consumer_identity);
    return idle && native_idle;
}
extern "C" int64_t neko_nv_user_pages_check(uint64_t arg) {
    if (!sysinfo::integration_test_requested() || !sleepable_context() || !proc::fd_current())
        return proc::kErrNotSupported;
    const auto mode = static_cast<uint32_t>(arg & (pmm::kPageSize - 1));
    const uint64_t address = arg & ~(pmm::kPageSize - 1);
    if (mode > 2 || !address || address >= proc::kUserEnd) return proc::kErrBadArgument;
    if (!neko_nv_user_pages_idle()) return proc::kErrBusy;
    {
        sync::ScopedLock guard(registry_lock);
        if (fixture_active || !records_idle_locked()) return proc::kErrBusy;
        fixture_active = true;
    }
    // Synchronous exact wrapper exercise. No raw token is accepted from or
    // returned to the test process; no token survives the normal call.
    // The core's separate #52 fixtures test unmap/fork/exit/exec retirement.
    const bool ok = neko_nv_user_pages_fixture(address, mode);
    bool idle;
    {
        sync::ScopedLock guard(registry_lock);
        idle = fixture_active && records_idle_locked();
    }
    const bool native_idle = user_pin::consumer_records_idle(&consumer_identity);
    if (!idle || !native_idle) panic("nvidia: user pin fixture retained an actual owner");
    {
        sync::ScopedLock guard(registry_lock);
        if (!fixture_active || !records_idle_locked()) panic("nvidia: user pin fixture owner changed");
        fixture_active = false;
    }
    return ok ? 1 : proc::kErrIo;
}
