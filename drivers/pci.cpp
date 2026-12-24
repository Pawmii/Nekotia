// Compiled once per PCI module. Only the selected match and probe enter that image.
#include "module.hpp"

using namespace neko;
namespace neko::drivers {
static bool matches(const pci::Device& d) {
#if defined(DRV_ahci)
    return d.class_code == 1 && d.subclass == 6 && d.prog_if == 1;
#elif defined(DRV_nvme)
    return d.class_code == 1 && d.subclass == 8 && d.prog_if == 2;
#elif defined(DRV_xhci)
    return d.class_code == 0x0c && d.subclass == 3 && d.prog_if == 0x30;
#elif defined(DRV_hda)
    return d.class_code == 4 && d.subclass == 3;
#elif defined(DRV_bochs)
    return d.vendor_id == 0x1234 && d.device_id == 0x1111;
#elif defined(DRV_realtek)
    return d.vendor_id == 0x10ec && (d.device_id == 0x8168 || d.device_id == 0x8139);
#else
    if (d.vendor_id != 0x1af4) return false;
#if defined(DRV_virtio_blk)
    return d.device_id == 0x1001 || d.device_id == 0x1042;
#elif defined(DRV_virtio_net)
    return d.device_id == 0x1000 || d.device_id == 0x1041;
#elif defined(DRV_virtio_input)
    return d.device_id == 0x1052;
#elif defined(DRV_virtio_gpu)
    return d.device_id == 0x1050;
#else
#error Missing PCI match
#endif
#endif
}

void DRIVER_PROBE(uint32_t index);
#if defined(DRV_bochs)
bool detach_bochs();
#endif
struct ProbeReservation { uint32_t index; uint64_t token; };
static ProbeReservation devices[pci::kMaxDevices];
static uint32_t count;
static uint8_t probe_owner; // software lifetime identity in this signed module
}  // namespace neko::drivers

using namespace neko::drivers;

int64_t driver_load() {
    for (uint32_t i = 0; i < pci::count(); ++i) {
        if (!matches(*pci::get(i))) continue;
        uint64_t token;
        if (pci::reserve(i, &probe_owner, pci::ReservationPurpose::LegacyProbe, token) !=
            pci::ReservationResult::Reserved) continue;
        // Probe() is void: the reservation records that this driver may have
        // touched the function, even if initialization later returns early.
        devices[count++] = {i, token};
        DRIVER_PROBE(i);
    }
    return 0;
}

int64_t driver_unload() {
#if defined(DRV_bochs)
    if (!detach_bochs()) return proc::kErrBusy;
    for (uint32_t i = 0; i < count; ++i) {
        auto& d = devices[i];
        if (!d.token) continue;
        if (!pci::release_reservation(d.index, &probe_owner, pci::ReservationPurpose::LegacyProbe, d.token))
            return proc::kErrBusy;
        d.token = 0;
    }
    return 0;
#else
    // Existing probes can publish IRQ handlers, DMA queues and worker threads,
    // even on partial initialisation. None has a complete detach path yet.
    return count ? proc::kErrBusy : 0;
#endif
}

int64_t driver_ioctl(uint64_t request, uint64_t arg) {
    if (request == kVersion) return kAbi;
    if (request == kMatches) return count;
    if (request != kPciId) return proc::kErrNotSupported;
    if (arg >= count) return proc::kErrBadArgument;
    const auto* d = pci::get(devices[arg].index);
    return (uint32_t(d->vendor_id) << 16) | d->device_id;
}
