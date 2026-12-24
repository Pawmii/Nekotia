// Internal native PMM/VMM ownership bridge. Not a driver/user-facing PFN API.
#pragma once
#include <neko/types.hpp>

namespace neko::pmm::user_backing {
// Fresh tagged order-0 page, transferred exactly once to a private user PTE.
void* allocate();
bool adopt(uint64_t physical);
bool mapped(uint64_t physical);
bool tagged(uint64_t physical);
// Only VMM calls retain after checking the present, private current-process
// leaf under its page-table lock. Neither accepts untagged or foreign RAM.
bool retain(uint64_t physical);
// Drop an actual pin. If the mapping owner was already dropped and this is
// the last lease, the frame returns to the buddy allocator synchronously.
bool put(uint64_t physical, bool& returned);
} // namespace neko::pmm::user_backing
