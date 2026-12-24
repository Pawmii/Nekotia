// 16550 UART on COM1, 115200 baud 8N1, bounded polled transmit.
#include <neko/runtime.hpp>
#include "serial_tx_internal.hpp"

namespace neko::serial {
namespace {

constexpr uint16_t kCom1 = 0x3f8;
struct Com1 {
    uint8_t read(uint16_t offset) { return cpu::inb(kCom1 + offset); }
    void write(uint16_t offset, uint8_t value) { cpu::outb(kCom1 + offset, value); }
    void pause() { cpu::pause(); }
};
Com1 g_com1;
constinit detail::Transmitter<Com1> g_tx(g_com1);
uint8_t g_announced = 0;

} // namespace

void init() {
    if (g_tx.init() != TxState::Ready) return;
    uint8_t old = 0;
    if (!__atomic_compare_exchange_n(&g_announced, &old, uint8_t(1), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    // The first line traverses the actual port and is locally drained.
    // The second line reports that checked result, not remote reception.
    constexpr uint8_t probe[] = "\n[serial] native UART TX probe\n";
    if (g_tx.write(probe, sizeof(probe) - 1, true).status != TxStatus::Drained) return;
    constexpr uint8_t confirmed[] = "[serial] local TX drain verified (not receiver)\n";
    g_tx.write(confirmed, sizeof(confirmed) - 1, true);
}

TxReceipt write_bounded(const uint8_t* data, size_t length, bool drain) {
    return g_tx.write(data, length, drain);
}
TxReceipt write_text_bounded(const char* text) { return g_tx.write_text(text); }
TxHealth health() { return g_tx.health(); }
void write_char(uint8_t c) { g_tx.write(&c, 1, false); }

}  // namespace neko::serial
