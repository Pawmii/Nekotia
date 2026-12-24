#pragma once
#include <neko/runtime.hpp>

// C entry points are offsets in the signed image. An unsuccessful load must leave
// no callbacks behind. Unload must quiesce the device or return kErrBusy.
extern "C" int64_t driver_load();
extern "C" int64_t driver_unload();
extern "C" int64_t driver_ioctl(uint64_t request, uint64_t arg);

namespace neko::drivers {
constexpr uint64_t kVersion = 0xd000, kMatches = 0xd001, kPciId = 0xd002;
constexpr uint32_t kAbi = 1;
}
