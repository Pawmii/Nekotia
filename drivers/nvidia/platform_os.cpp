// Native host platform services. The boot-wide tick is the only currently
// calibrated global time source; do not invent sub-tick precision or assume
// invariant, synchronized per-CPU TSCs.
#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#include <nekotia.gen.hpp> // actual Nekotia kernel version, not Linux uname
#include "port.h"
#include "platform_os.h"
#include "worker_join.h"

using namespace neko;
namespace {
uint64_t monotonic_highwater;

struct TimeCheck {
    sync::Semaphore request, response;
    uint64_t second;
    uint32_t refs;
};
constexpr unsigned kRounds = 4;

void release_check(TimeCheck* c) {
    if (__atomic_sub_fetch(&c->refs, 1u, __ATOMIC_ACQ_REL) == 0) heap::free(c);
}

void time_reader(uint64_t arg) {
    auto* c = reinterpret_cast<TimeCheck*>(arg);
    for (unsigned i = 0; i < kRounds; ++i) {
        c->request.wait();
        // Go through the actual C ABI in the second kernel thread.
        uint64_t t = neko_nv_platform_uptime();
        __atomic_store_n(&c->second, t, __ATOMIC_RELEASE);
        c->response.signal();
    }
    release_check(c);
}

void log_number(log::Level level, const char* prefix, uint64_t value, const char* suffix) {
    char line[160];
    str::copy(line, prefix, sizeof(line));
    auto n = str::length(line);
    n += fmt::udec(line + n, value);
    str::copy(line + n, suffix, sizeof(line) - n);
    log::write(level, line);
}
}

extern "C" uint64_t neko_nv_time_ns() {
    constexpr uint64_t scale = 1000000;
    uint64_t ms = time::uptime_ms();
    // Never wrap a monotonic timestamp, even after centuries of uptime.
    uint64_t candidate = ms > ~0ull / scale ? ~0ull : ms * scale;
    // Every CPU sees one shared, linearizable nondecreasing clock. Atomic
    // max prevents a stale tick read or migration from regressing an
    // ordered sequence of calls. Equal values are allowed (1ms resolution).
    uint64_t prev = __atomic_load_n(&monotonic_highwater, __ATOMIC_SEQ_CST);
    while (candidate > prev) {
        if (__atomic_compare_exchange_n(&monotonic_highwater, &prev, candidate,
                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return candidate;
    }
    return prev;
}

extern "C" int neko_nv_time_handoff_check() {
    auto* c = static_cast<TimeCheck*>(heap::alloc_zeroed(sizeof(TimeCheck)));
    if (!c) return 0;
    c->refs = 2;
    sched::WorkerJoin worker{};
    if (!sched::spawn_joinable("nv-clock-check", time_reader, reinterpret_cast<uint64_t>(c), worker)) {
        heap::free(c);
        return 0;
    }
    bool ok = true;
    // Semaphores define an ordering between the calling thread and actual
    // scheduled worker. A stale CPU sample cannot violate that ordering.
    for (unsigned i = 0; i < kRounds; ++i) {
        uint64_t first = neko_nv_platform_uptime();
        c->request.signal();
        c->response.wait();
        uint64_t second = __atomic_load_n(&c->second, __ATOMIC_ACQUIRE);
        ok &= first <= second && second <= neko_nv_platform_uptime();
    }
    // The last response precedes the worker's own final reference drop
    // and return epilogue. Retain our reference until actual retirement.
    nv_worker::join(worker, "nvidia: clock handoff worker did not retire");
    release_check(c);
    if (ok) term::write("[nvidia] actual clock handoff CPU worker joined before diagnostic owner release\n");
    return ok;
}

extern "C" uint64_t neko_nv_native_page_size() {
    static_assert(pmm::kPageSize && (pmm::kPageSize & (pmm::kPageSize - 1)) == 0);
    return pmm::kPageSize;
}

extern "C" const char* neko_nv_kernel_version() {
    return Nekotia::OS::Kernel::Version;
}

extern "C" int neko_nv_integration_test() { return sysinfo::integration_test_requested(); }

extern "C" void neko_nv_log_xid(uint32_t xid) {
    // Keep the useful Xid number in the native error ring. Raw variadic
    // payloads can include kernel/user addresses and client data; the adapter
    // deliberately does not format them into public serial/dmesg output.
    log_number(log::Error, "nvidia: Xid ", xid, " (payload redacted)");
}

extern "C" uint32_t neko_nv_stack_dump() {
    if (!neko_nv_can_sleep()) {
        log::warn("nvidia: RM stack unavailable in atomic/early context");
        return 0;
    }
    auto* t = sched::current();
    if (!t || !t->stack_size || t->stack_top < t->stack_size) {
        log::warn("nvidia: RM stack bounds unavailable");
        return 0;
    }
    uint64_t lo = t->stack_top - t->stack_size;
    uint64_t hi = t->stack_top;
    uint64_t frame = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
    auto valid = [lo, hi](uint64_t p) {
        return hi >= 16 && p >= lo && p <= hi - 16 && (p & 7u) == 0;
    };
    if (!valid(frame)) {
        log::warn("nvidia: RM stack is not the current kernel thread's stack");
        return 0;
    }

    // Walk only the actual executing kernel stack. Never read a frame from
    // user memory or print raw addresses/return slots/source filesystem
    // paths. Driver/module code may not have a symbol in the kernel table;
    // report unresolved frames honestly rather than attributing them.
    log::warn("nvidia: RM stack trace (symbol names only)");
    uint32_t count = 0;
    while (count < 12 && valid(frame)) {
        const auto* words = reinterpret_cast<const uint64_t*>(frame);
        uint64_t ret = words[1];
        if (ret < 0xffff800000000000ull) break; // no user-address symbol lookup
        crash::Symbol s = crash::symbolize(ret - 1);
        char line[192];
        str::copy(line, "nvidia: frame ", sizeof(line));
        auto n = str::length(line);
        n += fmt::udec(line + n, count);
        str::copy(line + n, ": ", sizeof(line) - n);
        n = str::length(line);
        str::copy(line + n, s.function ? s.function : "<unresolved kernel/module symbol>", sizeof(line) - n);
        log::warn(line);
        ++count;
        uint64_t next = words[0];
        if (next <= frame) break;
        frame = next;
    }
    log_number(log::Warn, "nvidia: RM stack frames=", count, " (bounded)");
    return count;
}

extern "C" void neko_nv_bugcheck(uint32_t code) {
    log_number(log::Error, "nvidia: fatal RM bugcheck ", code, " (payload redacted)");
    panic("NVIDIA resource manager fatal bugcheck; see numeric reason in log");
}
