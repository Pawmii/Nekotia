// The Nekotia stop screen. See neko/crash.hpp.
//
// Layout (160×50 console at 1280×800):
//    /\_/\    NEKOTIA HAS STOPPED                       ← title drawn 2× large
//   ( x.x )   Котик упал. …
//    > ^ <
//   STOP 0x0000000E  PAGE_FAULT
//   exception / message / where (C# file:line)
//   ── call stack ── (symbolized from the table embedded at link time)
//   ── cpu ──        (only for CPU exceptions)
//   ── system ──
//   press R to reboot
#include <neko/crash.hpp>
#include <neko/runtime.hpp>
#include <neko/speaker.hpp>
#include <neko/splash.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>

// ---------------------------------------------------------------- embedded symbol table (scripts/gen-symbols.py)

struct SymFunc {
    uint64_t address;
    uint32_t size;
    uint32_t name;  // offset into strings
};
struct SymLine {
    uint32_t offset;  // address - kSymbolBase
    uint32_t line;    // 0 = end of sequence
    uint32_t file;    // index into files
};
struct SymTable {
    uint64_t function_count;
    uint64_t line_count;
    uint64_t file_count;
    const SymFunc* functions;
    const SymLine* lines;
    const uint32_t* files;  // offsets into strings
    const char* strings;
};

// Weak: absent in the first link pass and in host builds.
extern "C" __attribute__((weak)) const SymTable neko_symtab;

namespace neko::crash {
namespace {

constexpr uint64_t kSymbolBase = 0xffffffff80000000ull;

// Palette of the stop screen.
constexpr uint32_t kBg = 0x2A0F3D;
constexpr uint32_t kText = 0xF2E7FF;
constexpr uint32_t kMuted = 0xB49CC8;
constexpr uint32_t kAccent = 0xFF7AB6;
constexpr uint32_t kChipFg = 0x2A0F3D;
constexpr uint32_t kGood = 0x8FE3A8;
constexpr uint32_t kWarn = 0xFFD37A;

struct Report {
    StopCode code;
    uint32_t vector;  // CPU exceptions only
    const char* code_name;
    const char* exception;  // C#-style exception type
    const char* message;
    const char* detail;     // extra line ("write to non-present page …")
    uint64_t detail_address;
    const char* file;
    int32_t line;
    const char* function;
    const CpuState* cpu;
    uint64_t first_return;  // software crashes: return address into the failing code
    uint64_t frame;         // rbp to start the stack walk from
};

// Published once, including to the NMI handler; only the first crash
// owns the emergency diagnostic and the ordinary fatal report.
bool g_crashing = false;
static_assert(__atomic_always_lock_free(sizeof(g_crashing), nullptr));

const char* const kVectorNames[32] = {
    "DIVIDE_ERROR", "DEBUG", "NMI", "BREAKPOINT", "OVERFLOW", "BOUND_RANGE_EXCEEDED", "INVALID_OPCODE",
    "DEVICE_NOT_AVAILABLE", "DOUBLE_FAULT", "COPROCESSOR_SEGMENT_OVERRUN", "INVALID_TSS", "SEGMENT_NOT_PRESENT",
    "STACK_SEGMENT_FAULT", "GENERAL_PROTECTION_FAULT", "PAGE_FAULT", "RESERVED_15", "X87_FLOATING_POINT",
    "ALIGNMENT_CHECK", "MACHINE_CHECK", "SIMD_FLOATING_POINT", "VIRTUALIZATION", "CONTROL_PROTECTION",
    "RESERVED_22", "RESERVED_23", "RESERVED_24", "RESERVED_25", "RESERVED_26", "RESERVED_27",
    "HYPERVISOR_INJECTION", "VMM_COMMUNICATION", "SECURITY", "RESERVED_31",
};

// ---------------------------------------------------------------- output helpers

void color(uint32_t fg, uint32_t bg = kBg) { console::set_colors(fg, bg); }
void text(const char* s) { term::write(s); }
void nl() { term::write_char('\n'); }
void hex(uint64_t v) { term::write_hex(v); }
void dec(uint64_t v) { term::write_udec(v); }

void hex16(uint64_t v) {  // fixed width: 0xffffffff80001234
    static constexpr char kDigits[] = "0123456789abcdef";
    text("0x");
    for (int shift = 60; shift >= 0; shift -= 4) term::write_char(uint8_t(kDigits[(v >> shift) & 0xF]));
}

void hex8(uint32_t v) {  // stop codes: 0x0000000E
    static constexpr char kDigits[] = "0123456789ABCDEF";
    text("0x");
    for (int shift = 28; shift >= 0; shift -= 4) term::write_char(uint8_t(kDigits[(v >> shift) & 0xF]));
}

void pad(size_t written, size_t width) {
    for (size_t i = written; i < width; ++i) term::write_char(' ');
}

void section(const char* title) {
    nl();
    color(kAccent);
    text("  ── ");
    text(title);
    text(" ");
    for (size_t i = str::length(title); i < 40; ++i) text("─");
    nl();
    color(kText);
}

void label(const char* name) {
    color(kMuted);
    text("  ");
    text(name);
    pad(str::length(name), 11);
    color(kText);
}

void reg(const char* name, uint64_t v) {
    color(kMuted);
    text("  ");
    pad(str::length(name), 3);
    text(name);
    text(" ");
    color(kText);
    hex16(v);
}

// "Nekotia::OS::Commands::Crash" is printed as-is; the table already stores C#-style names for C# code.
void location(const Symbol& s, uint64_t address) {
    if (s.function) {
        color(kText);
        text(s.function);
        if (s.offset) {
            color(kMuted);
            text("+");
            hex(s.offset);
        }
    } else {
        color(kMuted);
        text("?? ");
        hex(address);
    }
    if (s.file) {
        color(kMuted);
        text("  at ");
        color(kWarn);
        text(s.file);
        text(":");
        dec(s.line);
    }
    color(kText);
}

// ---------------------------------------------------------------- CPU details

uint64_t read_cr(int n) {
#if NEKO_HOSTED
    (void)n;
    return 0;
#else
    uint64_t v = 0;
    switch (n) {
        case 0: __asm__ volatile("mov %%cr0, %0" : "=r"(v)); break;
        case 2: __asm__ volatile("mov %%cr2, %0" : "=r"(v)); break;
        case 3: __asm__ volatile("mov %%cr3, %0" : "=r"(v)); break;
        case 4: __asm__ volatile("mov %%cr4, %0" : "=r"(v)); break;
    }
    return v;
#endif
}

// What a .NET developer would call this CPU exception.
void classify(Report& r) {
    const CpuState& f = *r.cpu;
    switch (f.vector) {
        case 0:
            r.exception = "System.DivideByZeroException";
            r.message = "Attempted to divide by zero (or the quotient overflowed).";
            break;
        case 4:
            r.exception = "System.OverflowException";
            r.message = "Arithmetic overflow (INTO).";
            break;
        case 5:
            r.exception = "System.IndexOutOfRangeException";
            r.message = "BOUND range exceeded.";
            break;
        case 6:
            r.exception = "System.InvalidProgramException";
            r.message = "The CPU met an invalid instruction (ud2, a corrupted return address or a jump into data).";
            break;
        case 8: {
            uint64_t cr2 = read_cr(2);
            bool guard = vmm::is_stack_guard(cr2) || vmm::is_stack_guard(f.rsp - 8);
            r.exception = "System.StackOverflowException";
            r.message = guard ? "The kernel stack overflowed into its guard page (deep or infinite recursion, or a huge stackalloc)."
                              : "Double fault: an exception happened while handling another one — usually a stack overflow.";
            if (guard) {
                r.detail = "guard page hit at";
                r.detail_address = vmm::is_stack_guard(cr2) ? cr2 : f.rsp - 8;
            }
            break;
        }
        case 13:
            r.exception = "System.AccessViolationException";
            r.message = "General protection fault: non-canonical address, bad segment or a privileged instruction.";
            break;
        case 14: {
            uint64_t cr2 = read_cr(2);
            bool present = f.error_code & 1, write = f.error_code & 2, fetch = f.error_code & 16;
            bool null_ref = cr2 < 0x10000;
            r.exception = null_ref ? "System.NullReferenceException" : "System.AccessViolationException";
            r.message = null_ref               ? "Object reference not set to an instance of an object (access near address 0)."
                        : vmm::is_stack_guard(cr2) ? "Access to a kernel stack guard page (stack overflow)."
                        : present && fetch     ? "Attempted to execute memory that is not executable (NX: heap, stack or data)."
                        : present && write     ? "Attempted to write read-only memory (kernel code or constant data)."
                        : present              ? "Access to a page the kernel is not allowed to touch."
                                               : "Attempted to read or write memory that is not mapped.";
            if (vmm::is_stack_guard(cr2)) r.exception = "System.StackOverflowException";
            r.detail = fetch ? (present ? "instruction fetch from a non-executable page at" : "instruction fetch from an unmapped page at")
                       : write ? (present ? "write to a protected page at" : "write to an unmapped page at")
                               : (present ? "read from a protected page at" : "read from an unmapped page at");
            r.detail_address = cr2;
            break;
        }
        case 3:
            r.exception = "System.Diagnostics.Debugger.Break";
            r.message = "Breakpoint (int3) without a debugger attached.";
            break;
        default:
            r.exception = "CPU exception";
            r.message = "The processor raised an exception the kernel does not handle.";
    }
}

// ---------------------------------------------------------------- stack walk

bool plausible(uint64_t rbp) {
    if (rbp == 0 || (rbp & 7) != 0) return false;
#if !NEKO_HOSTED
    if (rbp < 0xffff800000000000ull) return false;  // kernel stacks live in the higher half
#endif
    return true;
}

void frame_line(int index, uint64_t address, bool is_return) {
    Symbol s = symbolize(is_return ? address - 1 : address);
    color(kMuted);
    text("  #");
    dec(index);
    text(index < 10 ? "  " : " ");
    hex16(address);
    text("  ");
    location(s, address);
    nl();
}

void stack(const Report& r) {
    section("call stack");
    int index = 0;
    uint64_t rbp = r.frame;
    if (r.cpu) {
        frame_line(index++, r.cpu->rip, false);
        // rip outside any known function (a jump into data, a bad function pointer): the caller's
        // return address is still on top of the stack.
        if (&neko_symtab && !symbolize(r.cpu->rip).function && plausible(r.cpu->rsp))
            frame_line(index++, *reinterpret_cast<uint64_t*>(r.cpu->rsp), true);
    } else if (r.first_return) {
        frame_line(index++, r.first_return, true);
        rbp = plausible(rbp) ? *reinterpret_cast<uint64_t*>(rbp) : 0;  // skip the crash entry point's own frame
    }
    uint64_t last = 0, repeats = 0;
    for (uint64_t walked = 0; index < 14 && plausible(rbp) && walked < 1000000; ++walked) {
        auto* frame = reinterpret_cast<uint64_t*>(rbp);
        uint64_t ret = frame[1];
        if (ret == 0) break;
        if (ret == last) {
            ++repeats;  // recursion: fold identical frames into one line
        } else {
            if (repeats) {
                color(kMuted);
                text("      … the frame above repeats ");
                dec(repeats);
                text(" more times\n");
                repeats = 0;
            }
            frame_line(index++, ret, true);
            last = ret;
        }
        uint64_t next = frame[0];
        if (next <= rbp) break;  // the stack grows down; callers are at higher addresses
        rbp = next;
    }
    if (repeats) {
        color(kMuted);
        text("      … the frame above repeats ");
        dec(repeats);
        text(" more times\n");
    }
    if (!&neko_symtab) {
        color(kMuted);
        text("  (no symbol table in this build — use: addr2line -e build/nekotia.elf <address>)\n");
    }
}

// ---------------------------------------------------------------- screen

void title(const Report& r) {
    display::emergency_reset();  // buffer 0 on screen: a display server may have flipped to another
    splash::abort();             // crashed while booting: the splash goes, the log is what matters now
    console::set_paused(false);  // take the screen back from a display server
    bool screen = console::ready();
    color(kText);
    console::clear();
    console::set_cursor_visible(false);
    text("\n");
    color(kAccent);
    text("     /\\_/\\\n");
    text("    ( x.x )\n");
    text("     > ^ <\n");
    if (screen) {
        console::draw_large(16, 1, "NEKOTIA HAS STOPPED", kText, kBg, 2);
    } else {
        text("NEKOTIA HAS STOPPED\n");
    }
    color(kMuted);
    text("\n    Котик упал. The kernel hit an error it could not handle and stopped to keep your data safe.\n\n");

    // stop code chip
    text("    ");
    color(kChipFg, kAccent);
    text(" STOP ");
    hex8(uint32_t(r.code));
    text(" ");
    color(kText);
    text("  ");
    color(kAccent);
    text(r.code_name);
    nl();
}

void details(const Report& r) {
    nl();
    if (r.exception) {
        label("exception");
        color(kWarn);
        text(r.exception);
        nl();
    }
    if (r.message) {
        label("message");
        text(r.message);
        nl();
    }
    if (r.detail) {
        label("detail");
        text(r.detail);
        text(" ");
        hex(r.detail_address);
        nl();
    }
    label("where");
    if (r.file) {
        if (r.function) {
            text(r.function);
            color(kMuted);
            text("  at ");
        }
        color(kWarn);
        text(r.file);
        text(":");
        dec(uint64_t(r.line));
        color(kText);
    } else {
        uint64_t at = r.cpu ? r.cpu->rip : r.first_return;
        location(symbolize(r.cpu ? at : at - 1), at);
    }
    nl();
}

void registers(const CpuState& f) {
    section("cpu state");
    reg("rip", f.rip); reg("rsp", f.rsp); reg("rbp", f.rbp); reg("rflags", f.rflags); nl();
    reg("rax", f.rax); reg("rbx", f.rbx); reg("rcx", f.rcx); reg("rdx", f.rdx); nl();
    reg("rsi", f.rsi); reg("rdi", f.rdi); reg("r8", f.r8); reg("r9", f.r9); nl();
    reg("r10", f.r10); reg("r11", f.r11); reg("r12", f.r12); reg("r13", f.r13); nl();
    reg("r14", f.r14); reg("r15", f.r15); reg("cr0", read_cr(0)); reg("cr2", read_cr(2)); nl();
    reg("cr3", read_cr(3)); reg("cr4", read_cr(4)); reg("err", f.error_code); reg("cs", f.cs); nl();
}

void system_state() {
    section("system");
    uint64_t ms = time::uptime_ms();
    label("uptime");
    dec(ms / 1000);
    text(".");
    uint64_t frac = ms % 1000;
    if (frac < 100) text("0");
    if (frac < 10) text("0");
    dec(frac);
    text(" s");
    color(kMuted);
    text("    cpu ");
    color(kText);
    text(sysinfo::cpu_brand());
    nl();

    label("thread");
    if (sched::running()) {
        text(sched::current_name());
        text(" (#");
        dec(sched::current_id());
        text(")");
        color(kMuted);
        text(" of ");
        color(kText);
        dec(sched::thread_count());
        text(" threads, ");
        dec(sched::context_switches());
        text(" context switches");
    } else {
        text("boot (scheduler not started)");
    }
    nl();

    label("heap");
    term::write_size(heap::used_bytes());
    text(" used of ");
    term::write_size(heap::total_bytes());
    text(", ");
    dec(heap::block_count());
    text(" blocks, check ");
    if (heap::check()) {
        color(kGood);
        text("ok");
    } else {
        color(kAccent);
        text("CORRUPTED");
    }
    color(kMuted);
    text("    pages ");
    color(kText);
    dec(pmm::free_pages());
    text(" free");
    nl();
    label("build");
    text("runtime " __DATE__ " " __TIME__ ", clang " __clang_version__);
    nl();
}

// ---------------------------------------------------------------- hold R to reboot

// R must be held this long; a ring at the bottom of the screen fills while it is, and empties (faster) when
// it is let go. Interrupts are off, so time is the TSC, and keys are polled: the PS/2 controller and the USB
// keyboard (usb::emergency_poll), both as set-1 scancodes (R: 0x13 pressed, 0x93 released).
constexpr uint64_t kHoldMs = 3000;
bool g_r_down = false;
bool g_e0 = false;
uint64_t g_last_tsc = 0;
float g_hold = 0;          // 0…1
int g_drawn_step = -1;     // what the ring on screen shows (in 1/120)

void scancode(uint8_t code) {
    if (code == 0xE0) {
        g_e0 = true;
        return;
    }
    if (!g_e0 && (code & 0x7F) == 0x13) g_r_down = !(code & 0x80);
    g_e0 = false;
}

void poll_keys() {
    for (int i = 0; i < 16; ++i) {
        uint8_t status = cpu::inb(0x64);
        if (!(status & 1)) break;
        uint8_t data = cpu::inb(0x60);
        if (!(status & 0x20)) scancode(data);  // not from the mouse
    }
    usb::emergency_poll(&scancode);
}

float elapsed_ms() {  // since the last call
    uint64_t now = cpu::read_tsc();
    uint64_t mhz = sysinfo::cpu_mhz();
    float ms = g_last_tsc && mhz ? float(now - g_last_tsc) / float(mhz * 1000) : 0;
    g_last_tsc = now;
    return ms > 100 ? 100 : ms;
}

// The ring: centre bottom, a dim track, the filled arc clockwise from the top, an "R" inside.
void draw_ring(float fill) {
    if (!console::ready()) return;
    Framebuffer fb = console::framebuffer();
    const float radius = 26, width = 5;
    const int cx = int(fb.Width / 2), cy = int(fb.Height) - 56, box = int(radius + width) + 2;
    for (int y = cy - box; y <= cy + box; ++y) {
        if (y < 0 || y >= int(fb.Height)) continue;
        auto* row = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(fb.Address) + uint64_t(y) * fb.Pitch);
        for (int x = cx - box; x <= cx + box; ++x) {
            if (x < 0 || x >= int(fb.Width)) continue;
            float dx = float(x - cx) + 0.5f, dy = float(y - cy) + 0.5f;
            float d = float(math::sqrt(double(dx * dx + dy * dy)));
            float cover = 1 - math::abs(double(d - radius)) / (width / 2) ;  // 1 in the middle of the band
            cover = cover > 0 ? (cover * (width / 2) > 1 ? 1 : cover * (width / 2)) : 0;
            float angle = float(math::atan2(double(dx), double(-dy)));  // 0 at the top, clockwise
            if (angle < 0) angle += float(2 * math::kPi);
            bool filled = angle <= fill * float(2 * math::kPi);
            uint32_t color = filled ? kAccent : 0x5A3F70;
            auto mix = [](uint32_t a, uint32_t b, float t) {
                auto ch = [&](int s) {
                    float p = float((a >> s) & 255), q = float((b >> s) & 255);
                    return uint32_t(p + (q - p) * t + 0.5f) << s;
                };
                return ch(16) | ch(8) | ch(0);
            };
            row[x] = mix(kBg, color, cover);
        }
    }
    // "R" in the middle, the console font twice as large.
    uint32_t gw, gh, bpr;
    const uint8_t* g = console::glyph('R', gw, gh, bpr);
    if (!g) return;
    int x0 = cx - int(gw), y0 = cy - int(gh);
    for (uint32_t gy = 0; gy < gh * 2; ++gy) {
        auto* row = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(fb.Address) + uint64_t(y0 + int(gy)) * fb.Pitch);
        for (uint32_t gx = 0; gx < gw * 2; ++gx) {
            uint32_t bx = gx / 2;
            bool on = g[(gy / 2) * bpr + (bx >> 3)] & (0x80 >> (bx & 7));
            row[x0 + int(gx)] = on ? (fill > 0 ? kAccent : kMuted) : kBg;
        }
    }
    display::emergency_present();
}

// Polls the keys, moves and draws the ring; true once R has been held long enough.
bool reboot_key() {
    poll_keys();
    float ms = elapsed_ms();
    g_hold += g_r_down ? ms / float(kHoldMs) : -ms * 3 / float(kHoldMs);
    g_hold = g_hold < 0 ? 0 : g_hold > 1 ? 1 : g_hold;
    int step = g_hold > 0 ? int(g_hold * 120) + 1 : 0;  // 0 only when really empty
    if (step != g_drawn_step) {
        g_drawn_step = step;
        draw_ring(g_hold);
    }
    return g_hold >= 1;
}

// One best-effort native UART admission (bounded claim/poll/drain). It
// takes no ordinary output, framebuffer, log, heap or scheduler lock.
// Only a scalar STOP code is used; never examine potentially bad report
// pointers here. A failed/partial/busy receipt is not retried or treated
// as delivery. UART-local completion is not proof of remote receipt.
void early_stop(StopCode code) {
    uint8_t line[] = "\n[panic-early] STOP 0x00000000\n";
    constexpr size_t offset = sizeof("\n[panic-early] STOP 0x") - 1;
    constexpr char digits[] = "0123456789ABCDEF";
    static_assert(offset + 8 + 1 == sizeof(line) - 1);
    const uint32_t value = uint32_t(code);
    for (size_t i = 0; i < 8; ++i)
        line[offset + i] = uint8_t(digits[(value >> (28 - 4*i)) & 0xf]);
    (void)serial::write_bounded(line, sizeof(line) - 1, true);
}

NEKO_NORETURN void show(Report& r) {
    cpu::disable_interrupts();
    if (__atomic_exchange_n(&g_crashing, true, __ATOMIC_ACQ_REL)) {
        // A concurrent/nested crash must not compete for or steal the
        // first crash's serial owner. The original fatal stop remains.
        platform::stop_after_panic();
    }
    early_stop(r.code);
    smp::halt_others();  // NMI: the other CPUs stop where they are

    if (r.cpu) classify(r);
    title(r);
    details(r);
    stack(r);
    if (r.cpu) registers(*r.cpu);
    system_state();

    nl();
    color(kMuted);
    text("  Hold ");
    color(kAccent);
    text("R");
    color(kMuted);
    text(" for 3 seconds to reboot.  Report the STOP code and the call stack; addr2line -e build/nekotia.elf <address> gives the exact line.\n");
    serial::write("\n");
    display::emergency_present();  // GPUs that show nothing until told (virtio-gpu)

#if !NEKO_HOSTED
    // A sad little tune (HDA or the PC speaker; `nosound` mutes the speaker), and all along: hold R to reboot.
    elapsed_ms();
    reboot_key();  // the empty ring
    audio::play_stop_tune(&reboot_key);
    for (;;) {
        if (reboot_key()) {
            draw_ring(1);
            power::reboot();
        }
        speaker::wait_us(1000);
    }
#else
    platform::stop_after_panic();
#endif
}

Report software(StopCode code, const char* name, uint64_t ret, uint64_t frame) {
    Report r{};
    r.code = code;
    r.code_name = name;
    r.first_return = ret;
    r.frame = frame;
    return r;
}

}  // namespace

#define NEKO_CALLER uint64_t(__builtin_return_address(0)), uint64_t(__builtin_frame_address(0))

void unhandled_exception(const char* type, const char* message, const char* file, int32_t line, const char* function) {
    Report r = software(StopCode::UnhandledException, "UNHANDLED_EXCEPTION", NEKO_CALLER);
    r.exception = type;
    r.message = message ? message : "Exception of this type was thrown.";
    r.file = file;
    r.line = line;
    r.function = function;
    show(r);
}

void assert_failed(const char* message, const char* file, int32_t line, const char* function) {
    Report r = software(StopCode::AssertionFailed, "ASSERTION_FAILED", NEKO_CALLER);
    r.exception = "Debug.Assert";
    r.message = message;
    r.file = file;
    r.line = line;
    r.function = function;
    show(r);
}

void panic_at(const char* message, const char* file, int32_t line, const char* function) {
    Report r = software(StopCode::KernelPanic, "KERNEL_PANIC", NEKO_CALLER);
    r.message = message;
    r.file = file;
    r.line = line;
    r.function = function;
    show(r);
}

void fail(StopCode code, const char* message) {
    const char* name = code == StopCode::HeapCorruption ? "HEAP_CORRUPTION"
                       : code == StopCode::OutOfMemory  ? "OUT_OF_MEMORY"
                       : code == StopCode::Deadlock     ? "DEADLOCK"
                                                        : "KERNEL_PANIC";
    Report r = software(code, name, NEKO_CALLER);
    r.exception = code == StopCode::OutOfMemory ? "System.OutOfMemoryException" : nullptr;
    r.message = message;
    show(r);
}

void cpu_exception(const CpuState* state) {
    Report r{};
    r.code = StopCode(state->vector);
    r.vector = uint32_t(state->vector);
    r.code_name = state->vector < 32 ? kVectorNames[state->vector] : "UNKNOWN_VECTOR";
    r.cpu = state;
    r.frame = state->rbp;
    show(r);
}

bool in_progress() { return __atomic_load_n(&g_crashing, __ATOMIC_ACQUIRE); }

Symbol symbolize(uint64_t address) {
    Symbol s{nullptr, 0, nullptr, 0};
    if (!&neko_symtab) return s;
    const SymTable& t = neko_symtab;

    // Last function starting at or before the address.
    uint64_t lo = 0, hi = t.function_count;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (t.functions[mid].address <= address) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) {
        const SymFunc& f = t.functions[lo - 1];
        if (address < f.address + (f.size ? f.size : 1)) {
            s.function = t.strings + f.name;
            s.offset = address - f.address;
        }
    }

    // Last line-table row at or before the address.
    if (address >= kSymbolBase) {
        uint64_t offset = address - kSymbolBase;
        lo = 0, hi = t.line_count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (t.lines[mid].offset <= offset) lo = mid + 1;
            else hi = mid;
        }
        if (lo > 0 && t.lines[lo - 1].line != 0) {
            s.file = t.strings + t.files[t.lines[lo - 1].file];
            s.line = t.lines[lo - 1].line;
        }
    }
    return s;
}

}  // namespace neko::crash
