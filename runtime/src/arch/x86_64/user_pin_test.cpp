// Signed, integration-only exercise of the production current-user lease.
// The caller owns the test pages. No raw frames, lease IDs or copied bytes
// are returned to user space, and no arbitrary target process can be named.
#include <neko/runtime.hpp>
#include <neko/user_pin.hpp>
#include <neko/firmware_boot.hpp>

namespace neko::user_pin {
namespace {
sync::SpinLock test_lock;
uint8_t consumer, another_consumer;
Lease active;
constexpr uint8_t kFirst = 0x5a, kSecond = 0xa5, kWritten = 0x6d;
constexpr uint64_t kPage = pmm::kPageSize;

bool release_test(Lease& lease, uint32_t expected) {
    ReleaseInfo report{};
    return release(&consumer, lease, &report) == Result::Ok && !lease.id &&
           report.returned_pages == expected;
}

bool check_fixture(uint64_t va) {
    // Guest fixture: first page RW, second page read-only, third reserved
    // but never realized. Actual VA validation/pin rollback uses real PMM.
    Lease candidate;
    auto* process = proc::current();
    // Actual private mapping: a protection request cannot change its
    // ownership or cache type. These must perform no PTE change.
    if (!process || vmm::space_protect(process->pml4, va, vmm::PageFlags::Shared) ||
        vmm::space_protect(process->pml4, va, vmm::PageFlags::Uncached) ||
        vmm::space_protect(process->pml4, va, vmm::PageFlags::WriteCombining)) return false;
    if (acquire_current(&consumer, va + 1, 1, Access::Read, candidate) != Result::Invalid || candidate.id ||
        acquire_current(&consumer, va, kMaxLeasePages + 1, Access::Read, candidate) != Result::Invalid || candidate.id)
        return false;
    Result result = acquire_current(&consumer, va, 2, Access::ReadWrite, candidate);
    if (candidate.id) { release(&consumer, candidate); return false; }
    if (result != Result::Denied) return false; // later-page write denial rolls first pin back
    result = acquire_current(&consumer, va + 2 * kPage, 1, Access::Read, candidate);
    if (candidate.id) { release(&consumer, candidate); return false; }
    if (result != Result::NotMapped) return false;

    if (acquire_current(&consumer, va, 2, Access::Read, candidate) != Result::Ok) return false;
    uint8_t pair[2]{};
    Info report{};
    const uint8_t marker = 0;
    // Cross the actual page boundary, without writing through a read lease.
    bool good = inspect_current(&consumer, candidate, report) == Result::Ok &&
        report.pages == 2 && report.access == Access::Read && report.address_space_alive &&
        inspect_current(&another_consumer, candidate, report) == Result::Stale &&
        copy_from_current(&consumer, candidate, kPage - 1, pair, sizeof(pair)) == Result::Ok &&
        pair[0] == kFirst && pair[1] == kSecond &&
        copy_to_current(&consumer, candidate, kPage - 1, &marker, 1) == Result::Denied &&
        copy_from_current(&consumer, candidate, 2 * kPage, pair, 1) == Result::Invalid;
    if (!release_test(candidate, 0) || !good) return false;
    // Native per-frame pin-count saturation must reject, not wrap. All
    // successful pins are independent leases on this actual private page.
    Lease pins[kMaxPinsPerPage]{};
    uint32_t held = 0;
    while (held < kMaxPinsPerPage &&
           acquire_current(&consumer, va, 1, Access::Read, pins[held]) == Result::Ok) ++held;
    good = held == kMaxPinsPerPage &&
           acquire_current(&consumer, va, 1, Access::Read, candidate) == Result::Limit && !candidate.id;
    if (candidate.id) release(&consumer, candidate);
    while (held) if (!release_test(pins[--held], 0)) good = false;
    return good;
}

bool check_shared_rejected() {
    // proc::maps describes actual mapped file/object pages (e.g. the guest's
    // own memfd). Use only this process's mapping and never inspect its bytes.
    auto* process = proc::current();
    if (!process) return false;
    uint64_t address = 0;
    {
        sync::ScopedLock guard(process->lock);
        if (process->map_count) address = process->maps[0].start;
    }
    if (!address) return false;
    Lease candidate;
    auto read = acquire_current(&consumer, address, 1, Access::Read, candidate);
    if (candidate.id) { release(&consumer, candidate); return false; }
    auto write = acquire_current(&consumer, address, 1, Access::ReadWrite, candidate);
    if (candidate.id) { release(&consumer, candidate); return false; }
    return read == Result::Denied && write == Result::Denied;
}
} // namespace

int64_t diagnostic_begin_current(uint64_t address) {
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    if (!address || (address & (kPage - 1)) || address >= proc::kUserEnd ||
        3 * kPage > proc::kUserEnd - address) return proc::kErrBadArgument;
    sync::ScopedLock guard(test_lock);
    if (active.id) return proc::kErrBusy;
    if (!consumer_records_idle(&consumer)) return proc::kErrIo;
    const bool checked = check_fixture(address);
    const bool idle = consumer_records_idle(&consumer);
    if (!checked || !idle) return proc::kErrIo;
    if (acquire_current(&consumer, address, 1, Access::ReadWrite, active) != Result::Ok) return proc::kErrIo;
    uint8_t received = 0;
    const uint8_t marker = kWritten;
    Info info{};
    if (consumer_records_idle(&consumer) || !consumer_records_idle(&another_consumer) ||
        inspect_current(&consumer, active, info) != Result::Ok ||
        info.pages != 1 || info.access != Access::ReadWrite || !info.address_space_alive ||
        copy_to_current(&consumer, active, kPage - 1, &marker, 1) != Result::Ok ||
        copy_from_current(&consumer, active, kPage - 1, &received, 1) != Result::Ok || received != marker) {
        release(&consumer, active);
        return proc::kErrIo;
    }
    return 1;
}

int64_t diagnostic_step(uint64_t operation) {
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    if (operation < 1 || operation > 6) return proc::kErrBadArgument;
    sync::ScopedLock guard(test_lock);
    if (operation == 6) return check_shared_rejected() ? 1 : proc::kErrIo;
    Info info{};
    if (operation == 4) {
        // Test cleanup may release a retired lease, or one's own live one.
        // Unrelated current processes cannot force a live owner's release.
        if (!active.id) return consumer_records_idle(&consumer) ? 1 : proc::kErrIo;
        if (consumer_records_idle(&consumer) || inspect_lifetime(&consumer, active, info) != Result::Ok ||
            (info.address_space_alive && inspect_current(&consumer, active, info) != Result::Ok))
            return proc::kErrAccess;
        const auto released = release(&consumer, active);
        const bool idle = consumer_records_idle(&consumer);
        return released == Result::Ok && idle ? 1 : proc::kErrIo;
    }
    // Includes the real origin-retired step: a dead address space does not
    // retire this kernel owner's registered backing.
    if (!active.id || consumer_records_idle(&consumer)) return proc::kErrIo;
    uint8_t value = 0x11;
    if (operation == 2) {
        // A real forked child has its own page tables. Even if its VA and
        // copied data match, it cannot consume the parent's lease.
        return inspect_current(&consumer, active, info) == Result::Denied &&
               copy_from_current(&consumer, active, kPage - 1, &value, 1) == Result::Denied &&
               value == 0x11 && copy_to_current(&consumer, active, 0, &value, 1) == Result::Denied
               ? 1 : proc::kErrIo;
    }
    if (operation == 5) {
        // Same owner after mprotect of original buffer: no new write through
        // a previously write-capable lease, while its retained read survives.
        return inspect_current(&consumer, active, info) == Result::Ok &&
               copy_to_current(&consumer, active, kPage - 1, &value, 1) == Result::Denied &&
               copy_from_current(&consumer, active, kPage - 1, &value, 1) == Result::Ok && value == kWritten
               ? 1 : proc::kErrIo;
    }
    if (operation == 1) {
        // Original owner unmapped its page (the VA may be reused). Read the
        // retained old test marker internally only; a NEW write must fail.
        if (inspect_current(&consumer, active, info) != Result::Ok ||
            copy_to_current(&consumer, active, kPage - 1, &value, 1) != Result::Denied ||
            copy_from_current(&consumer, active, kPage - 1, &value, 1) != Result::Ok || value != kWritten)
            return proc::kErrIo;
    } else if (inspect_lifetime(&consumer, active, info) != Result::Ok || info.address_space_alive ||
               inspect_current(&consumer, active, info) != Result::Retired ||
               copy_from_current(&consumer, active, 0, &value, 1) != Result::Retired || value != 0x11) {
        // Owner has exec'd/exited: the permanent kernel lease retained the
        // frame without keeping the Process alive. No new data access.
        return proc::kErrIo;
    }
    Lease stale = active;
    // Return exactly one real deferred frame; detects any partial-pin leak.
    const bool released = release_test(active, 1);
    const bool idle = consumer_records_idle(&consumer);
    if (!released || !idle || inspect_lifetime(&consumer, stale, info) != Result::Stale ||
        release(&consumer, stale) != Result::Stale) return proc::kErrIo;
    term::write(operation == 1 ? "[nvidia] native user pin survived unmap and returned last backing page\n"
                               : "[nvidia] native user pin retired with independent backing release\n");
    return 1;
}
} // namespace neko::user_pin
