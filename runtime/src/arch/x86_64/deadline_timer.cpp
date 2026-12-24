// Native HPET one-shot deadlines, independent from the LAPIC heartbeat.
// HPET register layout: Intel IA-PC HPET Specification rev. 1.0a, §2.3.
// Only a validated, unclaimed 64-bit HPET with an unused FSB comparator may
// enter the opt-in TCG integration fixture. No legacy replacement, IOAPIC
// routing guess, interrupt-remapping programming, TSC MSR or GPU callback.
#include <neko/deadline_timer.hpp>
#include <neko/dma_topology.hpp>
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>
#include <neko/platform.hpp>
#include "deadline_timer_internal.hpp"
namespace neko::deadline {
namespace {
constexpr uint32_t kGeneralCaps = 0x000, kGeneralConfig = 0x010, kGeneralStatus = 0x020, kCounter = 0x0f0;
constexpr uint32_t kTimerBase = 0x100, kTimerStride = 0x20;
constexpr uint64_t kEnable = 1, kLegacy = 2, kCounter64 = 1ull << 13;
constexpr uint64_t kIntLevel = 1ull << 1, kIntEnable = 1ull << 2, kPeriodic = 1ull << 3;
constexpr uint64_t kSize64 = 1ull << 5, kSetValue = 1ull << 6, kMode32 = 1ull << 8;
constexpr uint64_t kFsbEnable = 1ull << 14, kFsbCap = 1ull << 15;
constexpr uint64_t kModeMask = kIntLevel | kIntEnable | kPeriodic | kSetValue | kMode32 | kFsbEnable;
// Kernel-owned identity outside the PCI source space. Context remains safe
// after late MSI or failed retirement; no module storage is retained.
constexpr uint64_t kSource = ~uint64_t(1);
constexpr uint64_t kFsPerNs = 1000000, kGuardNs = 10000;
struct Slot {
    uint64_t generation, deadline;
    Callback callback;
    void* context;
    bool armed, active, closing, in_flight;
    sync::Semaphore done;
};
struct Hardware {
    volatile uint64_t* mmio;
    uint32_t timer_offset, period_fs;
    uint64_t lead_ticks, original_config, original_counter, original_timer, original_compare, original_route;
    uint64_t timer_mode, probe_deadline, watched_compare, watch_started_ms, watch_budget_ms;
    uint8_t vector;
    bool changed;
};
Hardware hw{};
Slot slots[kCapacity]{};
sync::SpinLock lock{};
sync::Semaphore probe_done{};
State service = State::Disabled;
uint64_t generation = 0, irq_count = 0;
arch::HpetDescription hpet{};
bool complete_inventory = false;
uint64_t read(uint32_t offset) { return hw.mmio[offset / 8]; }
void write(uint32_t offset, uint64_t val) { hw.mmio[offset / 8] = val; }
uint64_t ticks_for_ns(uint64_t ns) {
    // The declared horizon bounds this integer product.
    const uint64_t fs = ns * kFsPerNs;
    return fs / hw.period_fs + (fs % hw.period_fs != 0);
}
uint64_t ns_for_ticks(uint64_t ticks) {
    const uint64_t whole = ticks / kFsPerNs, rem = ticks % kFsPerNs;
    const uint64_t frac = rem * hw.period_fs / kFsPerNs;
    if (whole > (~uint64_t(0) - frac) / hw.period_fs) return ~uint64_t(0);
    return whole * hw.period_fs + frac;
}
bool thread_context() {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
    return (flags & (1u << 9)) && sched::running() && !exc::state()->irq_depth;
}
Slot* find(Token token) {
    if (token.slot >= kCapacity || !token.generation) return nullptr;
    auto& slot = slots[token.slot];
    return slot.active && slot.generation == token.generation ? &slot : nullptr;
}
void disable_locked() {
    hw.watched_compare = 0;
    if (hw.changed) {
        write(hw.timer_offset, hw.timer_mode);
        (void)read(hw.timer_offset); // flush before cancellation/retirement
    }
}
void fault_locked() {
    disable_locked();
    service = State::Fault;
    for (auto& slot : slots) slot.armed = false;
}
// A client polling status, cancelling or closing after an overdue comparator
// must not receive apparent success on a lost MSI/stalled counter. This is
// observation on API entry, not an autonomous heartbeat/watchdog. The isolated
// profile does not authorize future RM void timer callbacks.
void observe_failure_locked() {
    if (service != State::Ready || !hw.watched_compare) return;
    const uint64_t now = read(kCounter), grace = ticks_for_ns(250000000);
    if ((now >= hw.watched_compare && now - hw.watched_compare > grace) ||
        time::uptime_ms() - hw.watch_started_ms > hw.watch_budget_ms)
        fault_locked();
}
// Re-read counter after enabling, since target may pass while programming.
// Bounded retry with wider guard; expose failure rather than lose callbacks.
bool program_locked(uint64_t deadline) {
    disable_locked();
    uint64_t lead = hw.lead_ticks;
    const uint64_t max_lead = ticks_for_ns(1000000);
    for (unsigned attempt = 0; attempt < 7; ++attempt) {
        uint64_t now = read(kCounter);
        if (lead > ~uint64_t(0) - now) break;
        uint64_t target = deadline > now + lead ? deadline : now + lead;
        write(hw.timer_offset + 8, target);
        write(hw.timer_offset, hw.timer_mode | kIntEnable);
        const uint64_t mode = read(hw.timer_offset), compare = read(hw.timer_offset + 8);
        if ((mode & kModeMask) != ((hw.timer_mode | kIntEnable) & kModeMask) || compare != target) break;
        uint64_t armed_at = read(kCounter);
        if (armed_at < target) {
            hw.watched_compare = target;
            hw.watch_started_ms = time::uptime_ms();
            hw.watch_budget_ms = ns_for_ticks(target - armed_at) / 1000000 + 251;
            return true;
        }
        disable_locked();
        if (lead >= max_lead) break;
        lead = lead > max_lead / 2 ? max_lead : lead * 2;
    }
    fault_locked();
    return false;
}
bool reprogram_locked() {
    if (service != State::Ready) return false;
    bool pending = false;
    uint64_t next = ~uint64_t(0);
    for (auto& slot : slots) if (slot.active && slot.armed && !slot.closing) {
        pending = true;
        if (slot.deadline < next) next = slot.deadline;
    }
    if (!pending) { disable_locked(); return true; }
    return program_locked(next);
}
void interrupt(void*) {
    // MSI dispatcher owns EOI and preemption; HPET FSB delivers edge IRQ.
    {
        sync::ScopedLock guard(lock);
        if (service != State::Ready && service != State::Probing) return;
        ++irq_count;
        if (smp::cpu_index() != 0 || !exc::state()->irq_depth) {
            const bool probing = service == State::Probing;
            fault_locked();
            if (probing) probe_done.signal();
            return;
        }
        if (service == State::Probing) {
            if (read(kCounter) < hw.probe_deadline) {
                if (!program_locked(hw.probe_deadline)) probe_done.signal();
                return;
            }
            disable_locked();
            service = State::Ready;
            probe_done.signal();
            return;
        }
        // Real IRQ admission consumes this comparator assertion. A future arm
        // from this or another CPU installs a fresh compare/watch record.
        if (hw.watched_compare && read(kCounter) >= hw.watched_compare) disable_locked();
    }
    // Bounded admissions per interrupt. Close sees in_flight until callback
    // has fully returned; callback may rearm without this lock held.
    for (uint32_t n = 0; n < kCapacity; ++n) {
        Slot* chosen = nullptr;
        Callback callback = nullptr;
        void* context = nullptr;
        {
            sync::ScopedLock guard(lock);
            if (service != State::Ready) return;
            const uint64_t now = read(kCounter);
            for (auto& s : slots) {
                if (!s.active || !s.armed || s.closing || s.in_flight || s.deadline > now) continue;
                if (!chosen || s.deadline < chosen->deadline) chosen = &s;
            }
            if (!chosen) { reprogram_locked(); return; }
            chosen->armed = false;
            chosen->in_flight = true;
            callback = chosen->callback;
            context = chosen->context;
        }
        callback(context); // actual IRQ; no lock, sleep or allocation
        {
            sync::ScopedLock guard(lock);
            chosen->in_flight = false;
            if (chosen->closing) chosen->done.signal();
        }
    }
    sync::ScopedLock guard(lock);
    if (service == State::Ready) reprogram_locked();
}
bool tcg_guest() {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
    if (!(c & (1u << 31))) return false;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000u), "c"(0u));
    return a >= 0x40000000u && b == 0x54474354u && c == 0x43544743u && d == 0x47435447u;
}
enum class Probe { Available, Absent, NoFsb, Unsupported, Failed };
Probe configure(uint64_t hhdm, bool aperture_unclaimed) {
    if (!tcg_guest() || !complete_inventory || !sysinfo::apic_available() || !thread_context()) return Probe::Unsupported;
    const auto topology = dma_topology::firmware();
    // Isolated TCG fixture with no remapping unit. A valid DMAR/IVRS alone
    // does not establish current routing; refuse unknown or described units.
    if (topology.state != dma_topology::FirmwareState::Absent || topology.incomplete) return Probe::Unsupported;
    if (!hpet.present) return Probe::Absent;
    // Fixture address must come from the actual verified HPET table AND
    // agree with the single Q35 platform aperture. No arbitrary MMIO probes.
    if (hpet.phys != 0xfed00000ull || !aperture_unclaimed || !hhdm || hhdm >= vmm::kHeapBase || hpet.phys >= vmm::kHeapBase - hhdm ||
        4096 > vmm::kHeapBase - hhdm - hpet.phys || vmm::translate(hhdm + hpet.phys) != ~uint64_t(0)) return Probe::Unsupported;
    hw.mmio = static_cast<volatile uint64_t*>(vmm::map_mmio(hpet.phys, 4096));
    if (reinterpret_cast<uint64_t>(hw.mmio) != hhdm + hpet.phys || vmm::translate(hhdm + hpet.phys) != hpet.phys)
        return Probe::Failed;
    const uint64_t caps = read(kGeneralCaps);
    if (uint32_t(caps) != hpet.block_id || !(caps & kCounter64)) return Probe::Unsupported;
    hw.period_fs = uint32_t(caps >> 32);
    if (!hw.period_fs || hw.period_fs > 100000000u || !(caps & 0xffu)) return Probe::Unsupported;
    const uint32_t count = uint32_t((caps >> 8) & 31) + 1;
    hw.original_config = read(kGeneralConfig);
    if ((hw.original_config & kLegacy) || read(kGeneralStatus)) return Probe::Unsupported;
    bool any_fsb = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t offset = kTimerBase + i * kTimerStride;
        uint64_t timer = read(offset);
        any_fsb |= (timer & kFsbCap) != 0;
        if (timer & kIntEnable) return Probe::Unsupported;
        if (!hw.timer_offset && !(timer & (kPeriodic | kSetValue | kMode32)) &&
            (timer & (kSize64 | kFsbCap)) == (kSize64 | kFsbCap)) {
            hw.timer_offset = offset;
            hw.original_timer = timer;
        }
    }
    if (!hw.timer_offset) return any_fsb ? Probe::Unsupported : Probe::NoFsb;
    hw.lead_ticks = ticks_for_ns(kGuardNs);
    if (hw.lead_ticks < hpet.min_tick) hw.lead_ticks = hpet.min_tick;
    if (hw.lead_ticks >= ticks_for_ns(1000000)) return Probe::Unsupported;
    const uint64_t destination = irq::msi_address();
    if (destination > 0xffffffffull || (destination & 0xfff00000ull) != 0xfee00000ull) return Probe::Unsupported;
    hw.vector = irq::allocate_owned_msi(kSource, &hw, interrupt, nullptr, "hpet-deadline");
    if (!hw.vector) return Probe::Failed;
    bool programmed = false;
    {
        sync::ScopedLock guard(lock);
        hw.original_counter = read(kCounter);
        hw.original_route = read(hw.timer_offset + 0x10);
        hw.original_compare = read(hw.timer_offset + 8);
        hw.timer_mode = (hw.original_timer & ~kModeMask) | kFsbEnable;
        hw.changed = true;
        disable_locked();
        const uint64_t route = (destination << 32) | irq::msi_data(hw.vector);
        write(hw.timer_offset + 0x10, route);
        write(kGeneralConfig, hw.original_config | kEnable);
        if (read(hw.timer_offset + 0x10) == route && (read(kGeneralConfig) & (kEnable | kLegacy)) == kEnable) {
            const uint64_t now = read(kCounter), delta = ticks_for_ns(2000000);
            if (now <= ~uint64_t(0) - delta) {
                hw.probe_deadline = now + delta;
                service = State::Probing;
                programmed = program_locked(hw.probe_deadline);
            }
        }
        if (!programmed) fault_locked();
    }
    if (!programmed || probe_done.wait_for(250, false) != 1) {
        sync::ScopedLock guard(lock);
        fault_locked();
        return Probe::Failed;
    }
    sync::ScopedLock guard(lock);
    return service == State::Ready && irq_count ? Probe::Available : Probe::Failed;
}
bool stop() {
    if (!thread_context()) return false;
    {
        sync::ScopedLock guard(lock);
        for (auto& slot : slots) if (slot.active) return false;
        disable_locked();
        service = State::Disabled;
    }
    if (hw.vector && irq::retire_msi(hw.vector, kSource, &hw) != irq::MsiRetire::Retired) {
        sync::ScopedLock guard(lock);
        service = State::Fault; // static context remains valid, source masked
        return false;
    }
    sync::ScopedLock guard(lock);
    if (hw.changed) {
        // Restore the disabled comparator and route. If the counter was
        // stopped, restore exactly while disabled; never reset a running clock.
        write(hw.timer_offset, hw.original_timer & ~kIntEnable);
        write(hw.timer_offset + 8, hw.original_compare);
        write(hw.timer_offset + 0x10, hw.original_route);
        write(kGeneralConfig, hw.original_config);
        if (!(hw.original_config & kEnable)) write(kCounter, hw.original_counter);
        const bool restored = (read(kGeneralConfig) & (kEnable | kLegacy)) == (hw.original_config & (kEnable | kLegacy)) &&
            (read(hw.timer_offset) & kModeMask) == (hw.original_timer & kModeMask) &&
            read(hw.timer_offset + 8) == hw.original_compare && read(hw.timer_offset + 0x10) == hw.original_route &&
            ((hw.original_config & kEnable) || read(kCounter) == hw.original_counter);
        hw.changed = false;
        if (!restored) { service = State::Fault; return false; }
    }
    hw = {};
    return true;
}
} // namespace
Info info() {
    sync::ScopedLock guard(lock);
    observe_failure_locked();
    return {service, hw.period_fs, hw.period_fs ? ns_for_ticks(hw.lead_ticks) : 0, irq_count};
}
Result create(Callback cb, void* context, Token& out) {
    out = {};
    if (!cb) return Result::Invalid;
    sync::ScopedLock guard(lock);
    observe_failure_locked();
    if (service != State::Ready) return service == State::Fault ? Result::Fault : Result::Unavailable;
    if (generation == ~uint64_t(0)) return Result::Exhausted;
    for (uint32_t i = 0; i < kCapacity; ++i) if (!slots[i].active) {
        auto& s = slots[i]; s = {}; s.generation = ++generation; s.active = true;
        s.callback = cb; s.context = context; out = {s.generation, i}; return Result::Ok;
    }
    return Result::Exhausted;
}
Result arm(Token token, uint64_t delay_ns) {
    if (delay_ns > kMaxDelayNs) return Result::Invalid;
    sync::ScopedLock guard(lock);
    observe_failure_locked();
    if (service != State::Ready) return service == State::Fault ? Result::Fault : Result::Unavailable;
    Slot* s = find(token);
    if (!s) return Result::Invalid;
    if (s->closing) return Result::Busy;
    uint64_t now = read(kCounter), delta = ticks_for_ns(delay_ns);
    if (delta < hw.lead_ticks) delta = hw.lead_ticks;
    if (delta > ~uint64_t(0) - now) return Result::Invalid;
    s->deadline = now + delta; s->armed = true;
    return reprogram_locked() ? Result::Ok : Result::Fault;
}
Result cancel(Token token) {
    sync::ScopedLock guard(lock);
    observe_failure_locked();
    Slot* s = find(token);
    if (!s) return service == State::Disabled ? Result::Unavailable : Result::Invalid;
    if (s->closing) return Result::Busy;
    s->armed = false;
    return service == State::Ready && reprogram_locked() ? Result::Ok : Result::Fault;
}
Result destroy(Token token) {
    if (!thread_context()) return Result::Context;
    Slot* s;
    bool wait;
    {
        sync::ScopedLock guard(lock);
        observe_failure_locked();
        s = find(token);
        if (!s) return service == State::Disabled ? Result::Unavailable : Result::Invalid;
        if (s->closing) return Result::Busy;
        s->closing = true; s->armed = false;
        wait = s->in_flight;
        if (service == State::Ready) reprogram_locked();
    }
    if (wait) s->done.wait();
    sync::ScopedLock guard(lock);
    *s = {};
    return service == State::Ready ? Result::Ok : Result::Fault;
}
namespace arch {
bool parse_hpet(const uint8_t* p, uint32_t n, HpetDescription& out) {
    out = {};
    if (!p || n != 56 || mem::compare(p, "HPET", 4)) return false;
    uint32_t len, block; uint64_t address; uint16_t min_tick;
    mem::copy(&len, p + 4, 4); mem::copy(&block, p + 36, 4);
    mem::copy(&address, p + 44, 8); mem::copy(&min_tick, p + 53, 2);
    uint8_t checksum = 0;
    for (uint32_t i = 0; i < n; ++i) checksum = uint8_t(checksum + p[i]);
    // GAS SystemMemory, no bit offset, unspecified/64-bit width and access.
    // Block 0 only; full aligned single HPET page, not guessed I/O.
    if (len != n || checksum || p[40] != 0 || (p[41] != 0 && p[41] != 64) || p[42] ||
        (p[43] != 0 && p[43] != 4) || !address || (address & 4095) || address >= (1ull << 52) ||
        p[52] != 0 || !(block & 0xffu) || !(block & kCounter64)) return false;
    out = {address, block, min_tick, true}; return true;
}
void publish_hpet(HpetDescription description, bool complete) {
    hpet = complete ? description : HpetDescription{};
    complete_inventory = complete;
}
HpetDescription hpet_description() { return hpet; }
bool inventory_complete() { return complete_inventory; }
namespace {
struct TestResults {
    sync::Semaphore done;
    uint64_t counters[4];
    uint64_t milliseconds[4];
    unsigned order[4], count;
    bool bad;
};
struct TestEvent {
    TestResults* test;
    Token token;
    uint64_t earliest;
    unsigned id, runs;
    bool repeat;
};
void test_callback(void* opaque) {
    auto& e = *static_cast<TestEvent*>(opaque);
    auto& t = *e.test;
    uint64_t now = read(kCounter);
    if (!exc::state()->irq_depth || smp::cpu_index() || now < e.earliest || t.count >= 4 ||
        destroy(e.token) != Result::Context) t.bad = true;
    if (t.count < 4) {
        t.order[t.count] = e.id; t.counters[t.count] = now;
        t.milliseconds[t.count] = time::uptime_ms(); ++t.count;
    }
    if (e.repeat && ++e.runs == 1) {
        e.earliest = now + ticks_for_ns(1000000);
        if (arm(e.token, 1000000) != Result::Ok) t.bad = true;
    }
    t.done.signal();
}
void forbidden_callback(void* opaque) { __atomic_store_n(static_cast<bool*>(opaque), true, __ATOMIC_RELEASE); }
bool parser_check() {
    uint8_t b[56]{};
    mem::copy(b, "HPET", 4);
    uint32_t len = sizeof(b), block = 0x8086a201u;
    uint64_t phys = 0xfed00000ull;
    mem::copy(b + 4, &len, 4); mem::copy(b + 36, &block, 4); mem::copy(b + 44, &phys, 8);
    auto checksum = [&] { b[9] = 0; for (unsigned i = 0; i < sizeof(b); ++i) if (i != 9) b[9] -= b[i]; };
    checksum(); HpetDescription desc{};
    if (!parse_hpet(b, sizeof(b), desc) || !desc.present || desc.phys != phys || desc.block_id != block) return false;
    b[40] = 1; checksum(); if (parse_hpet(b, sizeof(b), desc)) return false; // port I/O
    b[40] = 0; b[44] = 1; checksum(); if (parse_hpet(b, sizeof(b), desc)) return false;
    b[44] = 0; checksum(); if (parse_hpet(b, sizeof(b)-1, desc)) return false;
    b[9] ^= 1; return !parse_hpet(b, sizeof(b), desc);
}
bool exercise() {
    TestResults t{};
    TestEvent early{&t, {}, 0, 1, 0, true}, late{&t, {}, 0, 3, 0, false}, middle{&t, {}, 0, 2, 0, false};
    Token doomed{}, capacity[kCapacity]{};
    bool forbidden = false;
    bool ok = true;
    auto check = [&](bool v) { ok &= v; };
    const auto before = info();
    check(before.state == State::Ready && before.period_fs && before.min_lead_ns && before.min_lead_ns < 1000000 && before.irq_count);
    check(create(test_callback, &early, early.token) == Result::Ok);
    check(create(test_callback, &middle, middle.token) == Result::Ok);
    check(create(test_callback, &late, late.token) == Result::Ok);
    check(create(forbidden_callback, &forbidden, doomed) == Result::Ok);
    // Bounded capacity, no allocator, fresh generation after final close.
    for (unsigned i = 0; i < kCapacity - 4; ++i) check(create(forbidden_callback, &forbidden, capacity[i]) == Result::Ok);
    Token excess{};
    check(create(forbidden_callback, &forbidden, excess) == Result::Exhausted && !excess.generation);
    for (unsigned i = 0; i < kCapacity - 4; ++i) if (capacity[i].generation) check(destroy(capacity[i]) == Result::Ok);
    check(arm(early.token, kMaxDelayNs + 1) == Result::Invalid);
    check(arm(doomed, 500000000) == Result::Ok && cancel(doomed) == Result::Ok);
    Token stale = doomed;
    check(destroy(doomed) == Result::Ok); doomed = {};
    check(create(forbidden_callback, &forbidden, doomed) == Result::Ok && doomed.generation != stale.generation);
    check(arm(stale, 0) == Result::Invalid);
    check(arm(doomed, 500000000) == Result::Ok && destroy(doomed) == Result::Ok); doomed = {};
    // Arm long before short; replace middle's first arm. Independent 1kHz
    // uptime must keep advancing through real HPET IRQs. The hardware
    // counter timestamps prove never early and deadline order; no promise
    // of sub-ms observed interrupt latency under a loaded hypervisor.
    const uint64_t start_ms = time::uptime_ms();
    if (ok) {
        early.earliest = read(kCounter) + ticks_for_ns(100000);
        check(arm(early.token, 100000) == Result::Ok);
    }
    if (ok) for (unsigned i = 0; i < 2; ++i) if (t.done.wait_for(500, false) != 1) { ok = false; break; }
    if (ok) {
        late.earliest = read(kCounter) + ticks_for_ns(40000000);
        check(arm(late.token, 40000000) == Result::Ok);
        check(arm(middle.token, 500000000) == Result::Ok && cancel(middle.token) == Result::Ok);
        middle.earliest = read(kCounter) + ticks_for_ns(20000000);
        check(arm(middle.token, 20000000) == Result::Ok);
    }
    if (ok) for (unsigned i = 0; i < 2; ++i) if (t.done.wait_for(500, false) != 1) { ok = false; break; }
    // Drain all tokens even on failure; no callback can retain stack contexts.
    if (early.token.generation) check(destroy(early.token) == Result::Ok);
    if (middle.token.generation) check(destroy(middle.token) == Result::Ok);
    if (late.token.generation) check(destroy(late.token) == Result::Ok);
    if (doomed.generation) check(destroy(doomed) == Result::Ok);
    check(t.count == 4 && !t.bad && t.order[0] == 1 && t.order[1] == 1 && t.order[2] == 2 && t.order[3] == 3);
    for (unsigned i = 1; i < 4; ++i) check(t.counters[i] >= t.counters[i-1] && t.milliseconds[i] >= t.milliseconds[i-1]);
    check(t.milliseconds[3] > start_ms && time::uptime_ms() >= t.milliseconds[3]);
    check(!__atomic_load_n(&forbidden, __ATOMIC_ACQUIRE));
    check(info().state == State::Ready && info().irq_count > before.irq_count);
    if (ok) {
        term::write("deadline-test: measured period fs="); term::write_udec(before.period_fs);
        term::write(" lead ns="); term::write_udec(before.min_lead_ns);
        term::write(" elapsed scheduler ms="); term::write_udec(t.milliseconds[3] - start_ms);
        term::write(" callbacks="); term::write_udec(t.count); term::write("\n");
    }
    return ok;
}
} // namespace
bool selftest(Profile profile, uint64_t hhdm, bool aperture_unclaimed) {
    if (info().state != State::Disabled || !parser_check()) return false;
    Probe result = configure(hhdm, aperture_unclaimed);
    term::write("deadline: HPET probe result="); term::write_udec(uint32_t(result)); term::write("\n");
    bool ok;
    if (profile == Profile::Present) ok = result == Probe::Available && exercise();
    else ok = result == (profile == Profile::NoFsb ? Probe::NoFsb : Probe::Absent) && !hw.changed && !hw.vector && !irq_count;
    const bool stopped = stop();
    Token no_token{}; bool forbidden = false;
    return ok && stopped && info().state == State::Disabled && create(forbidden_callback, &forbidden, no_token) == Result::Unavailable &&
        !no_token.generation && !forbidden;
}
} // namespace arch
} // namespace neko::deadline
