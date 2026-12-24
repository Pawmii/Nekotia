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
int64_t dispatch(const uint8_t* action, const uint8_t* name, uint64_t request, uint64_t arg);
bool selftest();
#endif
}
