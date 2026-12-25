// Native authenticated driver loader's private image-storage boundary.
// Hidden cross-TU native calls, not signed-module linker imports or user
// mapping input, device or DMA ownership.
#pragma once
#include <neko/types.hpp>

namespace neko::vmm::module_image {
struct Lease {
    uint64_t generation = 0;
    uint32_t slot = 0;
};
enum class Result : uint8_t { Ok, NoMemory, Limit, Unavailable };

// Sole callers are drivers::early_init (before any AP starts) and
// drivers::init (after the boot AP-launch phase). Layout is immutable and
// generated with the authenticated kernel/module catalogue.
__attribute__((visibility("hidden"))) void register_catalogue(const uint64_t* bases, const void* const* owners, uint32_t count);
__attribute__((visibility("hidden"))) void finish_early();
__attribute__((visibility("hidden"))) void enter_runtime();

// All lifecycle calls are serialized by the native loader (boot or its
// dispatcher mutex). The service allocates and keeps the actual PMM frames;
// no arbitrary virtual or physical mapping input. Uncertain ownership or
// acknowledgement fail-stops instead of returning a reusable lease/slot.
__attribute__((visibility("hidden"))) Result acquire(const void* owner, uint32_t slot, Lease& out);
__attribute__((visibility("hidden"))) void seal(const void* owner, Lease lease, uint32_t rx_end, uint32_t ro_end);
// After the actual module callback has proved its own resources retired.
// This is CPU image storage retirement, not a callback-quiescence service.
__attribute__((visibility("hidden"))) void retire(const void* owner, Lease& lease);

__attribute__((visibility("hidden"))) bool idle(const void* owner, uint32_t slot, uint64_t* retired_generation = nullptr);
__attribute__((visibility("hidden"))) bool live(const void* owner, Lease lease);
}
