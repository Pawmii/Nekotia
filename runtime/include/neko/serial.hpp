// Serial console (COM1). Formatting helpers live in runtime/src/core/print.cpp.
#pragma once

#include <neko/types.hpp>

namespace neko::serial {

// Native COM1 transmit-only service. UART acceptance and a locally empty
// transmitter are not confirmation of reception by any cable/terminal.
constexpr size_t kMaxTxMessage = 4096;
enum class TxStatus : uint8_t {
    Accepted, Drained, NotReady, Absent, Busy, Timeout, Fault, Invalid, Limit
};
enum class TxState : uint8_t {
    Uninitialized, Probing, Ready, Absent, Timeout, Fault, HostSink
};
struct TxReceipt {
    TxStatus status = TxStatus::NotReady;
    size_t accepted = 0;       // complete logical input bytes (LF requires both CR and LF on native)
    size_t emitted = 0;        // bytes submitted after THRE read, can include a partial CR/LF
};
struct TxHealth {
    TxState state = TxState::Uninitialized;
    uint64_t dropped_bytes = 0;    // known logical bytes rejected/dropped; cumulative modulo 2^64
    uint64_t truncated_calls = 0;  // legacy C-string suffixes beyond the bound (length unknown)
};

// Native bounded, non-sleeping, best-effort. No remote RX or recovery
// channel, no retry/reinitialization on a sticky hardware failure.
// Hosted compatibility writes stdout (not a native UART or bounded OS pipe).
void init();
TxReceipt write_bounded(const uint8_t* bytes, size_t length, bool drain = false);
TxReceipt write_text_bounded(const char* text);
TxHealth health();
void write_char(uint8_t c);        // existing SDK ABI, CR/LF on hardware

void write(const char* s);
void write(const uint8_t* s);
void write_hex(uint64_t value);
void write_dec(int64_t value);
void write_udec(uint64_t value);
void write_size(uint64_t bytes);   // "12 KiB", "255 MiB"

}  // namespace neko::serial

namespace neko::str {

size_t length(const char* s);
size_t length(const uint8_t* s);
bool equals(const char* a, const char* b);
bool equals(const uint8_t* a, const char* b);
inline bool equals(const uint8_t* a, const uint8_t* b) { return equals(a, reinterpret_cast<const char*>(b)); }
bool starts_with(const uint8_t* s, const char* prefix);
void copy(char* dst, const char* src, size_t capacity);  // always NUL-terminated (truncates)
inline uint8_t* bytes(const char* s) { return reinterpret_cast<uint8_t*>(const_cast<char*>(s)); }

}  // namespace neko::str
