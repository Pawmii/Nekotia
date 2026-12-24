#include "module.hpp"

// The kernel links the generated IRQ and syscall adapters to this boot image.
// Init of the individual devices still follows their [BootStep] phases.
int64_t driver_load() { return 0; }
int64_t driver_unload() { return neko::proc::kErrBusy; }
int64_t driver_ioctl(uint64_t request, uint64_t) {
    if (request == neko::drivers::kVersion) return neko::drivers::kAbi;
    return neko::proc::kErrNotSupported;
}
