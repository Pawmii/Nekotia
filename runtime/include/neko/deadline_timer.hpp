// Bounded native hard-IRQ one-shot deadlines. Currently enabled only by the
// isolated HPET integration fixture, never by ordinary boot or an RM adapter.
#pragma once
#include <neko/types.hpp>
namespace neko::deadline {
// Hardware resolution and minimum programming lead, not guaranteed IRQ latency.
// IRQ masking, virtualization and other handlers can delay delivery. Never early.
enum class State : uint8_t { Disabled, Probing, Ready, Fault };
enum class Result : uint8_t { Ok, Unavailable, Invalid, Busy, Exhausted, Fault, Context };
struct Info { State state; uint32_t period_fs; uint64_t min_lead_ns; uint64_t irq_count; };
struct Token { uint64_t generation; uint32_t slot; };
using Callback = void (*)(void*);
constexpr uint32_t kCapacity = 32;
constexpr uint64_t kMaxDelayNs = 3600ull * 1000000000ull;
#if NEKO_HOSTED
inline Info info() { return {}; }
inline Result create(Callback, void*, Token&) { return Result::Unavailable; }
inline Result arm(Token, uint64_t) { return Result::Unavailable; }
inline Result cancel(Token) { return Result::Unavailable; }
inline Result destroy(Token) { return Result::Unavailable; }
#else
Info info();
// Allocation-free, IRQ-safe. arm is relative to the actual hardware counter;
// replacing an arm is atomic. An admitted callback may still run after cancel;
// callbacks may rearm. Detected hardware failure changes state to Fault;
// API entry detects overdue compare/stalled counter. No autonomous loss
// watchdog or guaranteed latency; clients in this test must use bounded waits.
Result create(Callback callback, void* context, Token& out);
Result arm(Token token, uint64_t delay_ns);
Result cancel(Token token);
// Thread only: close admission, disarm, and wait for an admitted callback to
// return. On Ok or Fault the token is gone and callback context can be freed;
// Fault says timing failed, never delivery. No self/IRQ wait. Hold no lock
// the callback needs.
Result destroy(Token token);
#endif
}
