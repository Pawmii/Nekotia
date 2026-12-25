// Integration-boot exercise only: ordinary CPU RAM on four actual own
// anonymous Files, not a general mapping syscall or device/client grant.
#pragma once
#include <neko/types.hpp>

namespace neko::proc {
// Zero argument creates two independent native memfd backings (three pages)
// and a one-page per-open view of each, at offset one page. Atomically
// publishes four own descriptors: [RW view, backing A, RO view, backing B]
// packed into consecutive 8-bit fields, or a negative native Error.
// No caller-supplied source descriptor, address, pointer or extent.
int64_t per_open_ram_fixture(uint64_t argument);
}
