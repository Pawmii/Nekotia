// Private deterministic byte-I/O fixture. Instantiates the exact native
// bounded transmitter; never executes port I/O or claims a real UART.
#include "../../runtime/src/arch/x86_64/serial_tx_internal.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>

using namespace neko::serial;
using namespace neko::serial::detail;

namespace {

void require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "serial-tx-test: FAIL: %s\n", what);
        std::exit(1);
    }
}

struct Io;
using Tx = Transmitter<Io>;
struct Io {
    uint8_t lcr = 0x80, ier = 0xff, mcr = 0, rx = 0;
    bool absent = false, rx_stall = false, bad_rx = false, rx_pending = false;
    bool tx_stall = false, drain_stall = false;
    bool mcr_ignored = false;
    bool reenter = false;
    size_t stall_after = size_t(-1);
    uint32_t slow_period = 0;
    uint32_t lsr_reads = 0, reads = 0, writes = 0, pauses = 0;
    uint32_t slow_count = 0;
    Tx* owner = nullptr;
    TxReceipt nested{};
    std::vector<uint8_t> wire;

    uint8_t read(uint16_t offset) {
        ++reads;
        if (absent) return 0xff;
        if (offset == 5) {
            ++lsr_reads;
            if (reenter) {
                reenter = false;
                const uint8_t b = 'z';
                nested = owner->write(&b, 1, false);
            }
            if ((mcr & 0x10) == 0) {
                if (tx_stall || wire.size() >= stall_after) return 0;
                if (slow_period && ++slow_count % slow_period) return 0;
            }
            return (drain_stall ? 0x20 : 0x60) | (rx_pending && !rx_stall ? 1 : 0);
        }
        if (offset == 0) {
            rx_pending = false;
            return bad_rx ? 0 : rx;
        }
        if (offset == 1) return ier;
        if (offset == 3) return lcr;
        if (offset == 4) return mcr;
        return 0;
    }
    void write(uint16_t offset, uint8_t v) {
        ++writes;
        if (absent) return;
        if (offset == 3) lcr = v;
        else if (offset == 4 && !mcr_ignored) mcr = v;
        else if (offset == 1 && !(lcr & 0x80)) ier = v;
        else if (offset == 0 && !(lcr & 0x80)) {
            if (mcr & 0x10) rx = v, rx_pending = true;
            else wire.push_back(v);
        }
    }
    void pause() { ++pauses; }
};

void ready(Tx& tx, Io& io) {
    require(tx.init() == TxState::Ready, "local probe");
    require(io.mcr == 0x0f && io.lcr == 3 && io.ier == 0 && !io.rx_pending && io.wire.empty(),
            "normal mode, no loopback byte emitted, interrupts off even if DLAB was set");
    const auto writes = io.writes;
    require(tx.init() == TxState::Ready && io.writes == writes, "probe not repeated");
}

} // namespace

int main() {
    const uint8_t a = 'a';
    {
        Io io; Tx tx(io);
        require(tx.write(&a, 1, false).status == TxStatus::NotReady && io.reads == 0 && io.writes == 0,
                "cold write never touches port");
        io.absent = true;
        require(tx.init() == TxState::Absent && io.writes == 0, "floating LSR is absent without writes");
        const auto reads = io.reads;
        require(tx.write(&a, 1, false).status == TxStatus::Absent && io.reads == reads &&
                tx.health().dropped_bytes == 2, "sticky absence, counted drops");
    }
    {
        Io io; io.rx_stall = true; Tx tx(io);
        require(tx.init() == TxState::Timeout && io.mcr == 0x0f && io.pauses == kWaitPolls,
                "loopback waits for receive-ready boundedly, exits loopback on timeout");
        const auto reads = io.reads;
        require(tx.write(&a, 1, false).status == TxStatus::Timeout && io.reads == reads,
                "sticky probe timeout");
    }
    {
        Io io; io.bad_rx = true; Tx tx(io);
        require(tx.init() == TxState::Fault && io.mcr == 0x0f, "wrong loopback byte is fault and normal mode");
    }
    {
        Io io; io.mcr_ignored = true; Tx tx(io);
        require(tx.init() == TxState::Fault && io.wire.empty(), "unverified loopback never transmits probe");
    }
    {
        Io io; Tx tx(io); ready(tx, io);
        const uint8_t bytes[] = {'a', '\n', 'b'};
        auto r = tx.write(bytes, sizeof(bytes), true);
        require(r.status == TxStatus::Drained && r.accepted == 3 && r.emitted == 4 &&
                io.wire == std::vector<uint8_t>({'a','\r','\n','b'}), "actual shared CRLF and TEMT receipt");
        io.owner = &tx; io.reenter = true;
        r = tx.write(&a, 1, false);
        require(r.status == TxStatus::Accepted && io.nested.status == TxStatus::Busy &&
                io.nested.accepted == 0 && tx.health().dropped_bytes == 1 && io.wire.back() == 'a',
                "bounded reentrant admission, no forced ownership");
        const auto before = io.wire.size();
        require(tx.write(nullptr, 1, false).status == TxStatus::Invalid &&
                tx.write(bytes, kMaxTxMessage + 1, false).status == TxStatus::Limit &&
                io.wire.size() == before, "invalid and overlimit before any dereference or port write");
        std::string full(kMaxTxMessage, 'x');
        require(tx.write_text(full.c_str()).status == TxStatus::Accepted &&
                tx.health().truncated_calls == 0, "exact cap accepted without truncation");
        full += 'y';
        r = tx.write_text(full.c_str());
        require(r.status == TxStatus::Limit && r.accepted == kMaxTxMessage &&
                tx.health().truncated_calls == 1 &&
                tx.health().dropped_bytes == kMaxTxMessage + 2, "bounded string suffix counted only as call");
    }
    {
        Io io; Tx tx(io); ready(tx, io);
        io.stall_after = 1;
        const uint8_t nl = '\n';
        const auto reads = io.lsr_reads;
        auto r = tx.write(&nl, 1, false);
        require(r.status == TxStatus::Timeout && r.accepted == 0 && r.emitted == 1 &&
                io.wire == std::vector<uint8_t>({'\r'}) && io.lsr_reads - reads == kWaitPolls + 1,
                "partial CRLF receipt and finite stalled TX");
        const auto after = io.reads;
        require(tx.write(&a, 1, true).status == TxStatus::Timeout && io.reads == after &&
                tx.health().dropped_bytes == 2, "sticky fault avoids repeated per-byte waits");
    }
    {
        Io io; Tx tx(io); ready(tx, io);
        io.drain_stall = true;
        auto r = tx.write(&a, 1, true);
        require(r.status == TxStatus::Timeout && r.accepted == 1 && r.emitted == 1 &&
                tx.health().dropped_bytes == 0 && io.wire.size() == 1, "accepted byte is not a drained transmitter");
    }
    {
        Io io; Tx tx(io); ready(tx, io);
        io.absent = true;
        const auto writes = io.writes;
        require(tx.write(&a, 1, false).status == TxStatus::Absent && io.writes == writes,
                "floating status during transmit is not ready");
    }
    {
        Io io; Tx tx(io); ready(tx, io);
        io.slow_period = kWaitPolls / 2;
        const std::string s(kMaxTxMessage, 'p');
        const uint32_t before = io.lsr_reads;
        auto r = tx.write(reinterpret_cast<const uint8_t*>(s.data()), s.size(), false);
        require(r.status == TxStatus::Timeout && r.accepted > 0 && r.accepted < s.size() &&
                r.emitted == r.accepted && io.lsr_reads - before == kMessagePolls,
                "whole-message budget despite periodic byte readiness");
    }
    std::puts("serial-tx-test: PASS (private bounded backend, not hardware)");
}
