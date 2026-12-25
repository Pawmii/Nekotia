// Kernel-only leases over the calling process's private, realized user RAM.
// No foreign PID/physical-address input, MMIO, shared mapping, or DMA grant.
#pragma once
#include <neko/types.hpp>

namespace neko::user_pin {

enum class Access : uint8_t { Read, ReadWrite };
enum class Result : uint8_t { Ok, Invalid, Denied, NotMapped, Limit, NoMemory, Stale, Retired };
// Non-recycled kernel capability, never an ioctl argument or user handle.
struct Lease { uint64_t id = 0; };
struct Info {
    uint32_t pages;
    Access access;
    bool address_space_alive;
};
struct ReleaseInfo { uint32_t returned_pages; }; // backing actually returned to PMM
constexpr uint32_t kMaxPinsPerPage = 15;
constexpr uint32_t kMaxLeasePages = 256; // bound each IRQ-disabled validation
constexpr uint32_t kMaxProcessPages = 1024;
constexpr uint32_t kMaxGlobalPages = 4096;
constexpr uint32_t kMaxCopyBytes = 4096;

// `consumer` is a stable identity of the trusted kernel client, not a user
// pointer. It must outlive all of its leases; no cookie reuse/module unload
// while leases survive. All operations require thread context (not an ISR).
// Acquire uses proc::current() only, captures the exact present
// private WB mappings and their access at that instant, and rolls everything
// back on failure. Realize anonymous pages by normal user access first.
// An unmapped VA may be reused, but the lease remains on the old backing.
Result acquire_current(const void* consumer, uint64_t address, uint32_t pages,
                       Access access, Lease& out);
Result inspect_current(const void* consumer, Lease lease, Info& out);
// Kernel consumer metadata only, including after the address space retires.
Result inspect_lifetime(const void* consumer, Lease lease, Info& out);
// Bounded trusted-kernel buffers only. The current process must still be the
// originating address space and the lease must permit the requested access.
// A new write also requires the same current writable mapping (no bypass of
// later mprotect/unmap); a retained read may observe its old detached backing.
// These are not user-copy APIs and never return a physical address.
Result copy_from_current(const void* consumer, Lease lease, uint64_t offset,
                         void* kernel_dst, uint32_t bytes);
Result copy_to_current(const void* consumer, Lease lease, uint64_t offset,
                       const void* kernel_src, uint32_t bytes);
// Release by the matching kernel consumer, independent of process lifetime.
// Future device-backed consumers must first stop accesses and revoke DMA;
// this API provides no device access by itself. No implicit waits on exit.
Result release(const void* consumer, Lease& lease, ReleaseInfo* out = nullptr);
// Read-only registered-owner snapshot, including leases whose originating
// address space retired. The trusted consumer must already serialize its
// own acquisitions/releases; this is not a callback-drain or admission gate.
bool consumer_records_idle(const void* consumer);

// Signed integration-test controls; no native user pointer is returned.
int64_t diagnostic_begin_current(uint64_t address);
int64_t diagnostic_step(uint64_t operation);

} // namespace neko::user_pin
