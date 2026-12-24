// Native display evidence. Read the synchronized boot snapshot, never access
// pixel contents, claim the display, or touch PCI configuration registers.
#include <neko/display.hpp>
#include <neko/pci.hpp>
#include "screen_os.h"

using namespace neko;

extern "C" void neko_nv_screen_snapshot(NekoNvScreenSnapshot* out) {
    if (!out) return;
    *out = {};
    display::BootFramebufferSnapshot s{};
    display::boot_snapshot(s);
    switch (s.state) {
        case display::BootFramebufferState::None: return;
        case display::BootFramebufferState::Invalid: out->state = NEKO_NV_SCREEN_INVALID; return;
        case display::BootFramebufferState::Active: out->state = NEKO_NV_SCREEN_BOOTFB; break;
        case display::BootFramebufferState::Replaced: out->state = NEKO_NV_SCREEN_REPLACED; break;
    }
    out->width = s.width;
    out->height = s.height;
    out->pitch = s.pitch;
    out->depth = s.bpp;
    out->physical = s.physical;
    out->bytes = s.bytes;
}

extern "C" int neko_nv_screen_unique(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                                      uint64_t physical, uint64_t bytes) {
    constexpr uint64_t kPhysicalEnd = 1ull << 52;
    if (!physical || !bytes || physical >= kPhysicalEnd || bytes > kPhysicalEnd - physical)
        return 0;
    bool found = false;
    uint64_t end = physical + bytes; // checked exclusive end
    for (uint32_t i = 0; i < pci::count(); ++i) {
        pci::Device p{};
        if (!pci::info(i, p)) return 0;
        if (p.segment == domain && p.bus == bus && p.device == slot && p.function == function) {
            if (found || p.vendor_id != 0x10de || p.device_id != 0x2504) return 0;
            found = true;
            continue;
        }
        // An overlapping BAR on any other function would make simple physical
        // attribution ambiguous. Don't assume the firmware enumerated it well.
        for (uint32_t b = 0; b < 6; ++b) {
            uint64_t base = p.bar_address[b], length = p.bar_size[b];
            if (!base || !length || (p.bar_flags[b] & pci::kBarIo)) continue;
            if (base >= kPhysicalEnd || length > kPhysicalEnd - base) return 0;
            if (physical < base + length && base < end) return 0;
        }
    }
    return found;
}
