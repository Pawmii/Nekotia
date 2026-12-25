#pragma once
#include <neko/types.hpp>

namespace neko::drivers {
#if NEKO_HOSTED
inline void list() {}
inline int64_t dispatch(const uint8_t*, const uint8_t*, uint64_t, uint64_t) { return -19; }
inline bool selftest() { return true; }
#else
void early_init();
void init();
void list();
// Private native query during the authenticated, synchronous NVIDIA load
// invocation. Only the exact current kernel initializer and signed entry
// can observe its nonrecycled epoch. No SYS, device or client admission.
uint64_t current_load_epoch(int64_t (*entry)());
// Exact successful loader publication, available to ordinary native thread
// context for the same authenticated entry. Not a privilege or unload lease.
uint64_t published_load_epoch(int64_t (*entry)());
int64_t dispatch(const uint8_t* action, const uint8_t* name, uint64_t request, uint64_t arg);
bool selftest();
#endif
}
