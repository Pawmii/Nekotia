// Private shared bounded 16550 implementation. The only native backend is
// COM1 PIO; host fixtures instantiate this exact code with private byte I/O.
#pragma once
#include <neko/serial.hpp>

namespace neko::serial::detail {

constexpr uint32_t kWaitPolls = 65536;
constexpr uint32_t kMessagePolls = 4194304;
constexpr uint32_t kClaimPolls = 1024;

template <typename Io>
class Transmitter {
    Io& io_;
    uint8_t state_ = uint8_t(TxState::Uninitialized);
    uint8_t claimed_ = 0;
    uint64_t dropped_ = 0;
    uint64_t truncated_ = 0;

    void state(TxState s) { __atomic_store_n(&state_, uint8_t(s), __ATOMIC_RELEASE); }
    TxStatus unavailable() const {
        switch (TxState(__atomic_load_n(&state_, __ATOMIC_ACQUIRE))) {
        case TxState::Ready: return TxStatus::Accepted;
        case TxState::Absent: return TxStatus::Absent;
        case TxState::Timeout: return TxStatus::Timeout;
        case TxState::Fault: return TxStatus::Fault;
        default: return TxStatus::NotReady;
        }
    }
    void failure(TxStatus s) {
        if (s == TxStatus::Absent) state(TxState::Absent);
        else if (s == TxStatus::Timeout) state(TxState::Timeout);
        else if (s == TxStatus::Fault) state(TxState::Fault);
    }
    TxStatus wait(uint8_t mask, uint32_t& remaining, bool loopback_rx = false) {
        for (uint32_t i = 0; i < kWaitPolls && remaining; ++i) {
            --remaining;
            const uint8_t lsr = io_.read(5);
            if (lsr == 0xff) return TxStatus::Absent; // floating/invalid port, not every flag ready
            if (loopback_rx && (lsr & 0x1e)) return TxStatus::Fault;
            if ((lsr & mask) == mask) return TxStatus::Accepted;
            io_.pause();
        }
        return TxStatus::Timeout;
    }
    bool claim() {
        for (uint32_t i = 0; i < kClaimPolls; ++i) {
            uint8_t old = 0;
            if (__atomic_compare_exchange_n(&claimed_, &old, uint8_t(1), false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return true;
            io_.pause();
        }
        return false;
    }
    void release() { __atomic_store_n(&claimed_, uint8_t(0), __ATOMIC_RELEASE); }

public:
    constexpr explicit Transmitter(Io& io) : io_(io) {}

    // One-shot boot probe. The ordinary programming contract stays COM1
    // 115200 8N1, IRQ disabled. Do not touch a known absent port. Once
    // configuration began, always leave loopback, including failed probes.
    TxState init() {
        uint8_t old = uint8_t(TxState::Uninitialized);
        if (!__atomic_compare_exchange_n(&state_, &old, uint8_t(TxState::Probing),
                                         false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return TxState(old);
        if (io_.read(5) == 0xff) {
            state(TxState::Absent);
            return TxState::Absent;
        }
        io_.write(3, 0x03);  // ensure IER is addressed, even if firmware left DLAB set
        io_.write(1, 0x00);  // interrupt enable off, as on the old console
        io_.write(3, 0x80);  // DLAB on
        io_.write(0, 0x01);
        io_.write(1, 0x00);
        io_.write(3, 0x03);  // 8N1, DLAB off
        io_.write(2, 0xc7);  // initialized/cleared FIFO
        io_.write(4, 0x1e);  // internal loopback

        uint32_t remaining = kMessagePolls;
        TxStatus result = TxStatus::Fault;
        if (io_.read(3) == 0x03 && io_.read(1) == 0 && (io_.read(4) & 0x1f) == 0x1e) {
            result = wait(0x20, remaining);
            if (result == TxStatus::Accepted) {
                io_.write(0, 0xae);
                result = wait(0x01, remaining, true);
                if (result == TxStatus::Accepted && io_.read(0) != 0xae)
                    result = TxStatus::Fault;
            }
            if (result == TxStatus::Accepted)
                result = wait(0x60, remaining);
        }
        io_.write(4, 0x0f);  // always leave loopback before publishing result
        const uint8_t mcr = io_.read(4);
        if (mcr == 0xff) result = TxStatus::Absent;
        else if ((mcr & 0x1f) != 0x0f) result = TxStatus::Fault;
        if (result == TxStatus::Accepted) state(TxState::Ready);
        else failure(result);
        return health().state;
    }

    TxHealth health() const {
        return {TxState(__atomic_load_n(&state_, __ATOMIC_ACQUIRE)),
                __atomic_load_n(&dropped_, __ATOMIC_RELAXED),
                __atomic_load_n(&truncated_, __ATOMIC_RELAXED)};
    }

    TxReceipt write(const uint8_t* data, size_t length, bool drain) {
        if (length && !data) return {TxStatus::Invalid, 0, 0};
        if (length > kMaxTxMessage) {
            __atomic_fetch_add(&dropped_, uint64_t(length), __ATOMIC_RELAXED);
            return {TxStatus::Limit, 0, 0};
        }
        TxReceipt r{unavailable(), 0, 0};
        if (r.status == TxStatus::Accepted) {
            if (!claim()) r.status = TxStatus::Busy;
            else {
                // Recheck after admission: a previous owner may have
                // discovered a fault. Never issue any PIO on a sticky error.
                r.status = unavailable();
                uint32_t remaining = kMessagePolls;
                auto emit = [&](uint8_t c) {
                    r.status = wait(0x20, remaining);
                    if (r.status != TxStatus::Accepted) return false;
                    io_.write(0, c);
                    ++r.emitted;
                    return true;
                };
                while (r.status == TxStatus::Accepted && r.accepted < length) {
                    const uint8_t c = data[r.accepted];
                    if (c == '\n' && !emit('\r')) break;
                    if (!emit(c)) break;
                    ++r.accepted;
                }
                if (r.status == TxStatus::Accepted && drain) {
                    r.status = wait(0x60, remaining);
                    if (r.status == TxStatus::Accepted) r.status = TxStatus::Drained;
                }
                failure(r.status);
                release();
            }
        }
        __atomic_fetch_add(&dropped_, uint64_t(length - r.accepted), __ATOMIC_RELAXED);
        return r;
    }

    // The old string ABI still accepts ordinary NUL-terminated strings;
    // never scan forever. Count truncated calls, not invented suffix sizes.
    TxReceipt write_text(const char* text) {
        if (!text) text = "(null)";
        size_t n = 0;
        while (n < kMaxTxMessage && text[n]) ++n;
        const bool truncated = n == kMaxTxMessage && text[n] != 0;
        if (truncated) __atomic_fetch_add(&truncated_, uint64_t(1), __ATOMIC_RELAXED);
        TxReceipt result = write(reinterpret_cast<const uint8_t*>(text), n, false);
        if (truncated && result.status == TxStatus::Accepted) result.status = TxStatus::Limit;
        return result;
    }
};

} // namespace neko::serial::detail
