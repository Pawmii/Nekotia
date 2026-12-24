#include <neko/usb.hpp>

namespace neko::usb {
static const Backend* current;
static ScancodeSink sink;
static const Backend* get() { return __atomic_load_n(&current, __ATOMIC_ACQUIRE); }
void install(const Backend* backend) {
    backend->keyboard(sink);
    __atomic_store_n(&current, backend, __ATOMIC_RELEASE);
}
uint32_t count() { auto* b = get(); return b ? b->count_devices() : 0; }
bool info(uint32_t index, Info& out) { auto* b = get(); return b && b->device_info(index, out); }
void set_keyboard_sink(ScancodeSink value) {
    sink = value;
    if (auto* b = get()) b->keyboard(value);
}
void emergency_poll(ScancodeSink value) { if (auto* b = get()) b->poll(value); }
Mouse mouse() { auto* b = get(); return b ? b->mouse_state() : Mouse{}; }
Stats stats() { auto* b = get(); return b ? b->statistics() : Stats{}; }
}  // namespace neko::usb
