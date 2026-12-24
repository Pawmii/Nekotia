// A software device with no IRQ or DMA ownership. The manager serializes IOCTL with unload.
#include "module.hpp"
using namespace neko;
static uint64_t start;

int64_t driver_load() {
    start = time::uptime_ms();
    return 0;
}
int64_t driver_unload() {
    start = 0;
    return 0;
}
int64_t driver_ioctl(uint64_t request, uint64_t) {
    switch (request) {
        case drivers::kVersion: return drivers::kAbi;
        case 0xd010: return time::uptime_ms() - start;
        case 0xd011: start = time::uptime_ms(); return 0;
        default: return proc::kErrNotSupported;
    }
}
