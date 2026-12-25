// User processes: the ELF loader, the process table, exit/wait, file descriptors and the
// system call table (see neko/process.hpp for the ABI and the address-space layout).
//
// Life of a process (one or more threads sharing an address space):
//   spawn  — read the program from the VFS, check the ELF, build a fresh address space (image +
//            stack with argc/argv), inherit fds 0–2 and the working directory, start a kernel
//            thread bound to it (sched::spawn_for)
//   start  — that thread loads a clean FPU state and drops to ring 3 (arch::enter_user)
//   run    — system calls arrive through neko_syscall_dispatch; CPU exceptions in ring 3 end the
//            process (user_exception) instead of stopping the kernel
//   exit   — exit(), kill, Ctrl+C or a fault fix the exit code and mark every thread kill_pending
//            (sched::interrupt also cuts short sleeps and interruptible waits); each thread ends
//            on its way back to ring 3 (check_killed). Once the last one is off its CPU,
//            thread_freed frees the address space, closes the files and wakes the parent in wait()
//   wait   — the parent collects the exit code and the Process record is freed
#include <neko/ipc.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/process.hpp>
#include <neko/linux.hpp>
#include <neko/runtime.hpp>
#include <neko/vfs.hpp>

#include "process_internal.hpp"
#include "user_pin_internal.hpp"

extern "C" uint64_t neko_user_copy(void* dst, const void* src, uint64_t length);  // syscall.S: 0 or -1 on #PF

namespace neko::proc {
namespace { struct FdFixture; void retire_fd_fixture(uint64_t subject, const FdFixture* expected = nullptr); }
struct FdReservationFixture {
    FdReservation reservation;
    uint64_t subject, image;
    int32_t fds[2];
    bool busy;
};
namespace detail {

// ---------------------------------------------------------------- process table

sync::SpinLock g_lock;
Process* g_processes = nullptr;
uint32_t g_next_pid = 1;
uint64_t g_next_fd_subject = 1;  // atomic, monotonically allocated, never wraps

bool initialize_fd_subject(Process* p) {
    uint64_t id = __atomic_load_n(&g_next_fd_subject, __ATOMIC_RELAXED);
    while (id && id != UINT64_MAX) {
        if (__atomic_compare_exchange_n(&g_next_fd_subject, &id, id + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            p->fd_subject = id;
            p->fd_image = 1;
            p->next_fd_generation = 1;
            return true;
        }
    }
    return false;
}

// Caller holds p->lock, or owns an as-yet unpublished Process.
bool slot_can_publish(Process* p, uint32_t count = 1) {
    return p->fd_subject && p->fd_image && p->next_fd_generation &&
           count <= UINT64_MAX - p->next_fd_generation;
}

bool slot_free(const Process* p, uint32_t fd) {
    return !p->files[fd] && !p->fd_pending[fd];
}

void stage_slot(Process* p, uint32_t fd, uint8_t flags,
                Process::LinuxSocket socket = {}, uint32_t dir = 0) {
    p->fd_generation[fd] = p->next_fd_generation++;
    p->fd_flags[fd] = flags;
    p->dir_index[fd] = dir;
    p->sockets[fd] = socket;
}

void publish_slot(Process* p, uint32_t fd, vfs::File* f, uint8_t flags,
                  Process::LinuxSocket socket = {}, uint32_t dir = 0) {
    if (!f || p->fd_pending[fd] || !slot_can_publish(p)) panic("proc: invalid live fd publication");
    stage_slot(p, fd, flags, socket, dir);
    p->files[fd] = f;
}

void clear_slot_metadata(Process* p, uint32_t fd) {
    p->fd_generation[fd] = 0;
    p->fd_flags[fd] = 0;
    p->dir_index[fd] = 0;
    p->sockets[fd] = {};
}

vfs::File* clear_slot(Process* p, uint32_t fd) {
    vfs::File* old = p->files[fd];
    if (!old) return nullptr; // ordinary close must not change a RESERVED slot
    if (p->fd_pending[fd]) panic("proc: overlapping live and reserved fd");
    p->files[fd] = nullptr;
    clear_slot_metadata(p, fd);
    return old;
}

vfs::File* cancel_pending_slot(Process* p, uint32_t fd) {
    vfs::File* old = p->fd_pending[fd];
    if (!old) return nullptr;
    if (p->files[fd]) panic("proc: overlapping reserved and live fd");
    p->fd_pending[fd] = nullptr;
    clear_slot_metadata(p, fd);
    return old;
}

bool ref_matches_locked(Process* p, const FdRef& ref) {
    return p && ref.file && ref.fd < kMaxFiles && ref.subject && ref.image && ref.generation &&
           p->fd_subject == ref.subject && p->fd_image == ref.image &&
           p->fd_generation[ref.fd] == ref.generation && p->files[ref.fd] == ref.file;
}

void record_ref_locked(Process* p, uint32_t fd, vfs::File* held, FdRef& out) {
    out.file = held;
    out.subject = p->fd_subject;
    out.image = p->fd_image;
    out.generation = p->fd_generation[fd];
    out.fd = fd;
}
uint32_t g_count = 0;

SyscallHandler g_syscalls[kMaxSyscalls];
bool g_report_faults = true;

void copy_name(uint8_t* dst, const char* src) {
    uint32_t i = 0;
    for (; src && src[i] && i < 23; ++i) dst[i] = uint8_t(src[i]);
    dst[i] = 0;
}

Process* find_locked(uint32_t pid) {
    for (Process* p = g_processes; p; p = p->next)
        if (p->pid == pid) return p;
    return nullptr;
}

void unlink_locked(Process* p) {
    for (Process** pp = &g_processes; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next;
            --g_count;
            return;
        }
    }
}

// ---------------------------------------------------------------- ELF64

struct ElfHeader {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct ProgramHeader {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPfExecute = 1, kPfWrite = 2;
constexpr uint64_t kPage = pmm::kPageSize;

bool add_overflows(uint64_t a, uint64_t b) { return a + b < a; }

constexpr uint32_t kPtInterp = 3, kPtNote = 4, kPtPhdr = 6;
constexpr uint64_t kMaxProgramSize = 64ull << 20;

// What the loader learnt about an executable.
struct ElfInfo {
    bool linux_abi;      // no Nekotia note: a Linux program (core/linux.cpp)
    uint64_t bias;       // added to every address (static-pie)
    uint64_t entry;      // with the bias
    uint64_t phdr;       // address of the program headers in memory (AT_PHDR), 0 if not loaded
    uint16_t phnum;
    uint64_t image_end;  // end of the highest segment (the brk heap starts above)
    char interp[64];     // PT_INTERP: the dynamic loader to run first ("" = none)
    uint64_t interp_base;  // where it was loaded (AT_BASE)
};

// Nekotia programs carry a note "Nekotia" (runtime/user/crt0.S). Old ones have nothing but PT_LOADs.
bool native_program(const uint8_t* data, const ElfHeader* h, const ProgramHeader* ph, uint64_t size) {
    bool only_loads = true;
    for (uint16_t i = 0; i < h->phnum; ++i) {
        const ProgramHeader& p = ph[i];
        if (p.type != kPtLoad) only_loads = false;
        if (p.type != kPtNote || p.filesz < 20 || p.offset + p.filesz > size) continue;
        for (uint64_t at = p.offset; at + 12 <= p.offset + p.filesz;) {
            uint32_t namesz, descsz;
            mem::copy(&namesz, data + at, 4);
            mem::copy(&descsz, data + at + 4, 4);
            if (namesz == 8 && at + 12 + 8 <= size && mem::compare(data + at + 12, "Nekotia", 8) == 0) return true;
            at += 12 + mem::align_up(namesz, 4) + mem::align_up(descsz, 4);
        }
    }
    return only_loads;
}

// Checks everything the loader relies on, so loading itself cannot fail on a bad file.
bool valid_elf(const uint8_t* data, uint64_t size, ElfInfo& info, bool interpreter = false) {
    if (size < sizeof(ElfHeader)) return false;
    auto* h = reinterpret_cast<const ElfHeader*>(data);
    if (h->ident[0] != 0x7F || h->ident[1] != 'E' || h->ident[2] != 'L' || h->ident[3] != 'F') return false;
    if (h->ident[4] != 2 || h->ident[5] != 1) return false;  // 64-bit, little endian
    if ((h->type != 2 && h->type != 3) || h->machine != 62) return false;  // ET_EXEC or ET_DYN, x86_64
    if (h->phentsize != sizeof(ProgramHeader) || h->phnum == 0 || h->phnum > 64) return false;
    if (h->phoff > size || h->phoff + uint64_t(h->phnum) * sizeof(ProgramHeader) > size) return false;
    auto* ph = reinterpret_cast<const ProgramHeader*>(data + h->phoff);

    info = {};
    info.linux_abi = !native_program(data, h, ph, size);
    if (h->type == 3) {  // position independent (Linux only): a pie program, or the dynamic loader itself
        if (!info.linux_abi) return false;
        info.bias = interpreter ? kLinuxInterpBase : kLinuxPieBase;
    } else if (interpreter) {
        return false;
    }
    uint64_t lowest = interpreter ? kLinuxInterpBase : info.linux_abi ? kLinuxImageMin : kUserImageBase;
    uint64_t highest = interpreter ? kLinuxInterpBase + (1ull << 30) : kUserAllocBase;
    bool entry_ok = false;
    for (uint16_t i = 0; i < h->phnum; ++i) {
        const ProgramHeader& p = ph[i];
        if (p.type == kPtInterp) {
            if (interpreter || !info.linux_abi || p.filesz < 2 || p.filesz > sizeof(info.interp) || p.offset + p.filesz > size)
                return false;
            mem::copy(info.interp, data + p.offset, p.filesz);
            info.interp[p.filesz - 1] = 0;
            continue;
        }
        if (p.type == kPtPhdr) info.phdr = p.vaddr + info.bias;
        if (p.type != kPtLoad) continue;
        uint64_t va = p.vaddr + info.bias;
        if (p.filesz > p.memsz || add_overflows(p.offset, p.filesz) || p.offset + p.filesz > size) return false;
        if (va < lowest || add_overflows(va, p.memsz) || va + p.memsz > highest) return false;
        if ((p.flags & kPfExecute) && h->entry + info.bias >= va && h->entry + info.bias < va + p.memsz) entry_ok = true;
        if (!info.phdr && h->phoff >= p.offset && h->phoff < p.offset + p.filesz) info.phdr = va + (h->phoff - p.offset);
        if (va + p.memsz > info.image_end) info.image_end = va + p.memsz;
    }
    info.entry = h->entry + info.bias;
    info.phnum = h->phnum;
    return entry_ok;
}

// Writes `length` bytes at user address `virt` of a space that is not active (through the HHDM).
void poke(uint64_t* pml4, uint64_t virt, const void* src, uint64_t length) {
    auto* from = static_cast<const uint8_t*>(src);
    while (length) {
        uint64_t phys = vmm::space_translate(pml4, virt);
        uint64_t chunk = kPage - (virt & (kPage - 1));
        if (chunk > length) chunk = length;
        if (phys != ~0ull) mem::copy(pmm::phys_to_virt(phys), from, chunk);
        virt += chunk;
        from += chunk;
        length -= chunk;
    }
}

// Maps fresh zeroed pages for [start, end) (page-aligned); widens pages that are already there.
bool map_pages(Process* p, uint64_t start, uint64_t end, vmm::PageFlags flags) {
    sync::ScopedLock guard(p->lock);
    for (uint64_t v = start; v < end; v += kPage) {
        if (vmm::space_translate(p->pml4, v) != ~0ull) {
            vmm::space_add_flags(p->pml4, v, flags);
            continue;
        }
        void* frame = pmm::user_backing::allocate();
        if (!frame) return false;
        if (!vmm::space_map(p->pml4, v, pmm::virt_to_phys(frame), flags)) {
            pmm::free_page(frame);
            return false;
        }
        ++p->user_pages;
    }
    return true;
}

// Where a new thread enters ring 3 (heap-allocated, freed by the thread before it gets there).
struct StartInfo {
    Process* process;
    uint64_t rip, rsp, arg0, arg1;
};

bool load_image(Process* p, const uint8_t* data, const ElfInfo& info, StartInfo& start) {
    auto* h = reinterpret_cast<const ElfHeader*>(data);
    auto* ph = reinterpret_cast<const ProgramHeader*>(data + h->phoff);
    for (uint16_t i = 0; i < h->phnum; ++i) {
        const ProgramHeader& s = ph[i];
        if (s.type != kPtLoad || s.memsz == 0) continue;
        vmm::PageFlags flags = vmm::PageFlags::None;
        if (s.flags & kPfWrite) flags = flags | vmm::PageFlags::Write;
        if (s.flags & kPfExecute) flags = flags | vmm::PageFlags::Execute;
        uint64_t va = s.vaddr + info.bias;
        uint64_t start = mem::align_down(va, kPage);
        uint64_t end = mem::align_up(va + s.memsz, kPage);
        if (!map_pages(p, start, end, flags)) return false;
        poke(p->pml4, va, data + s.offset, s.filesz);  // the rest (.bss) stays zero
    }
    start.rip = info.entry;
    return true;
}

// Arguments and environment of a new Linux program: NUL-separated strings, argv first.
struct ArgBlock {
    static constexpr uint32_t kMaxStrings = 256;
    static constexpr uint64_t kMaxBytes = 32 * 1024;
    char strings[kMaxBytes];
    uint64_t offsets[kMaxStrings];
    uint32_t argc, envc;
    uint64_t used;
    bool add(const char* s, uint64_t n) {
        if (argc + envc >= kMaxStrings || used + n + 1 > kMaxBytes) return false;
        offsets[argc + envc] = used;
        mem::copy(strings + used, s, n);
        strings[used + n] = 0;
        used += n + 1;
        return true;
    }
};

const char* const kLinuxEnvironment[] = {"PATH=/bin", "HOME=/home/neko", "TERM=vt100", "USER=neko",
                                         "LANG=C.UTF-8", "SSL_CERT_FILE=/etc/ssl/cert.pem", nullptr};

bool build_linux_stack_from(Process* p, const char* path, const ArgBlock& a, const ElfInfo& info, StartInfo& start);

// The Linux start from Nekotia's spawn(): argv[0] = the path, `args` split at spaces, the default environment.
bool build_linux_stack(Process* p, const char* path, const char* args, const ElfInfo& info, StartInfo& start) {
    auto* a = static_cast<ArgBlock*>(heap::alloc_zeroed(sizeof(ArgBlock)));
    if (!a) return false;
    bool ok = a->add(path, str::length(path));
    a->argc = 1;
    for (const char* s = args; ok && s && *s;) {
        while (*s == ' ') ++s;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != ' ') ++e;
        ok = a->add(s, uint64_t(e - s));
        ++a->argc;
        s = e;
    }
    for (const char* const* e = kLinuxEnvironment; ok && *e; ++e) {
        ok = a->add(*e, str::length(*e));
        ++a->envc;
    }
    ok = ok && build_linux_stack_from(p, path, *a, info, start);
    heap::free(a);
    return ok;
}

// A dynamically linked program: its loader (PT_INTERP) goes in too and runs first (AT_BASE says where).
bool load_interpreter(Process* p, ElfInfo& info, StartInfo& start) {
    if (!info.interp[0]) return true;
    uint8_t* data = nullptr;
    int64_t size = vfs::read_all(info.interp, data, kMaxProgramSize);
    if (size < 0) return false;
    ElfInfo li;
    bool ok = valid_elf(data, uint64_t(size), li, true);
    StartInfo ls{p, 0, 0, 0, 0};
    ok = ok && load_image(p, data, li, ls);
    heap::free(data);
    if (!ok) return false;
    info.interp_base = li.bias;
    start.rip = li.entry;
    return true;
}

// The Linux start: rsp → argc, argv[], NULL, envp[], NULL, auxv pairs, AT_NULL; strings and AT_RANDOM above.
bool build_linux_stack_from(Process* p, const char* path, const ArgBlock& a, const ElfInfo& info, StartInfo& start) {
    uint64_t stack_bytes = mem::align_up(a.used + (a.argc + a.envc) * 8 + 1024, kPage);
    if (stack_bytes < kUserStackMapped) stack_bytes = kUserStackMapped;
    if (!map_pages(p, kUserStackTop - stack_bytes, kUserStackTop, vmm::PageFlags::Write)) return false;
    const char* strings = a.strings;
    const uint64_t* offsets = a.offsets;
    uint32_t argc = a.argc, envc = a.envc;
    uint64_t used = a.used;
    uint64_t strings_at = mem::align_down(kUserStackTop - used, 16);
    poke(p->pml4, strings_at, strings, used);
    uint8_t random[16];
    for (int i = 0; i < 16; i += 8) {
        uint64_t r = linux_random64();
        mem::copy(random + i, &r, 8);
    }
    uint64_t random_at = strings_at - 16;
    poke(p->pml4, random_at, random, 16);

    auto* words = static_cast<uint64_t*>(heap::alloc((ArgBlock::kMaxStrings + 4 + 2 * 18) * 8));
    if (!words) return false;
    uint32_t n = 0;
    words[n++] = argc;
    for (uint32_t i = 0; i < argc; ++i) words[n++] = strings_at + offsets[i];
    words[n++] = 0;
    for (uint32_t i = 0; i < envc; ++i) words[n++] = strings_at + offsets[argc + i];
    words[n++] = 0;
    auto aux = [&](uint64_t key, uint64_t value) {
        words[n++] = key;
        words[n++] = value;
    };
    aux(3, info.phdr);      // AT_PHDR
    aux(4, sizeof(ProgramHeader));  // AT_PHENT
    aux(5, info.phnum);     // AT_PHNUM
    aux(6, kPage);          // AT_PAGESZ
    aux(7, info.interp_base);  // AT_BASE: the dynamic loader (0 = none)
    aux(8, 0);              // AT_FLAGS
    aux(9, info.entry);     // AT_ENTRY
    aux(11, 0);             // AT_UID
    aux(12, 0);             // AT_EUID
    aux(13, 0);             // AT_GID
    aux(14, 0);             // AT_EGID
    aux(16, 0);             // AT_HWCAP
    aux(17, 100);           // AT_CLKTCK
    aux(23, 0);             // AT_SECURE
    aux(25, random_at);     // AT_RANDOM
    aux(31, strings_at);    // AT_EXECFN
    aux(0, 0);              // AT_NULL
    uint64_t words_at = mem::align_down(random_at - n * 8, 16);
    poke(p->pml4, words_at, words, n * 8);
    heap::free(words);
    start.rsp = words_at;
    start.arg0 = 0;
    start.arg1 = 0;
    // brk heap: above the image, a gap left for safety.
    p->brk_start = p->brk_end = mem::align_up(info.image_end, kPage) + 16 * kPage;
    str::copy(p->exe, path, sizeof(p->exe));
    return true;
}

// Stack: [argv[0] … argv[n-1] strings][padding][argv pointers, NULL] ← rsp (16-byte aligned).
bool build_stack(Process* p, const char* name, const char* args, StartInfo& start) {
    constexpr uint32_t kMaxArgs = 32;
    constexpr uint64_t kMaxArgBytes = 2048;
    // The stack below these pages is reserved too: demand_page maps it as it grows.
    if (!map_pages(p, kUserStackTop - kUserStackMapped, kUserStackTop, vmm::PageFlags::Write)) return false;

    char strings[kMaxArgBytes];
    uint64_t offsets[kMaxArgs];
    uint32_t argc = 0;
    uint64_t used = 0;
    auto add = [&](const char* s, uint64_t n) {
        if (argc == kMaxArgs || used + n + 1 > kMaxArgBytes) return false;
        offsets[argc++] = used;
        mem::copy(strings + used, s, n);
        strings[used + n] = 0;
        used += n + 1;
        return true;
    };
    if (!add(name, str::length(name))) return false;
    for (const char* a = args; a && *a;) {
        while (*a == ' ') ++a;
        if (!*a) break;
        const char* b = a;
        while (*b && *b != ' ') ++b;
        if (!add(a, uint64_t(b - a))) return false;
        a = b;
    }

    uint64_t strings_at = mem::align_down(kUserStackTop - used, 16);
    poke(p->pml4, strings_at, strings, used);
    uint64_t pointers[kMaxArgs + 1];
    for (uint32_t i = 0; i < argc; ++i) pointers[i] = strings_at + offsets[i];
    pointers[argc] = 0;
    uint64_t argv_at = mem::align_down(strings_at - (argc + 1) * 8, 16);
    poke(p->pml4, argv_at, pointers, (argc + 1) * 8);

    start.arg0 = argc;
    start.arg1 = argv_at;
    start.rsp = argv_at;
    p->alloc_next = kUserAllocBase;
    return true;
}

// ---------------------------------------------------------------- process thread

alignas(16) uint8_t g_clean_fpu[512];
uint32_t g_foreground = 0;  // pid owning the console (0 = kernel shell)

// First code of every user thread (kernel mode, already on the process's page tables).
void thread_main(uint64_t arg) {
    auto* s = reinterpret_cast<StartInfo*>(arg);
    StartInfo start = *s;
    heap::free(s);
    check_killed();  // killed before it ever ran
    // Nothing of the kernel's FPU/SSE state may leak into the program.
    __asm__ volatile("fxrstor %0" : : "m"(g_clean_fpu));
    arch::enter_user(start.rip, start.rsp, start.arg0, start.arg1);
}

void init_clean_fpu() {
    static bool ready = false;
    if (ready) return;
    mem::set(g_clean_fpu, 0, sizeof(g_clean_fpu));
    g_clean_fpu[0] = 0x7F;  // FCW 0x037F: x87 exceptions masked, extended precision
    g_clean_fpu[1] = 0x03;
    reinterpret_cast<uint32_t*>(g_clean_fpu)[6] = 0x1F80;  // MXCSR: SSE exceptions masked
    ready = true;
}

// Starts one more thread of `p` (the counter p->threads is already incremented by the caller).
uint32_t start_thread(Process* p, const StartInfo& start) {
    auto* s = static_cast<StartInfo*>(heap::alloc(sizeof(StartInfo)));
    if (!s) return 0;
    *s = start;
    uint32_t tid = sched::spawn_for(p, reinterpret_cast<const char*>(p->name), &thread_main, reinterpret_cast<uint64_t>(s));
    if (!tid) heap::free(s);
    return tid;
}

// Closes every file descriptor and drops the working directory.
void close_files(Process* p) {
    // Private test references do not survive the real originating
    // process's last thread; no Process pointer is stored by the fixture.
    retire_fd_fixture(p->fd_subject);
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        vfs::File* f;
        {
            sync::ScopedLock guard(p->lock);
            f = p->fd_pending[i] ? cancel_pending_slot(p, i) : clear_slot(p, i);
        }
        vfs::close(f);
    }
    // Every actual pending File has already been canceled above. The
    // test-only token has no File/Process pointer and no surviving owner.
    if (auto* fixture = p->fd_reservation_fixture) {
        p->fd_reservation_fixture = nullptr;
        fixture->~FdReservationFixture();
        heap::free(fixture);
    }
    vfs::node_release(p->cwd);
    p->cwd = nullptr;
    // Only inactive/unpublished spaces reach this path, after their PTEs
    // have gone. Mapping leases are independent of ordinary FDs.
    if (p->pml4 && p->map_count) panic("proc: dropping mapping owners before space teardown");
    if (p->mapping_lock.is_locked()) panic("proc: teardown with live mapping transaction");
    for (uint32_t i = 0; i < p->map_count; ++i) {
        vfs::release_mapping(p->maps[i].file);
        p->maps[i] = {};
    }
    p->map_count = 0;
}

void release(Process* p) {
    // Failed/unpublished child has no active CPU. Destroy copied Shared
    // leaves before dropping the actual mapping owners.
    vmm::space_destroy(p->pml4);
    p->pml4 = nullptr;
    close_files(p);
    heap::free(p);
}

// fds 0–2 of a new process: the parent's, or the console for programs the kernel starts.
bool inherit_files(Process* p, Process* parent) {
    if (parent) {
        sync::ScopedLock guard(parent->lock);
        for (uint32_t i = 0; i < 3; ++i) {
            if (!parent->files[i]) continue;
            vfs::File* held = vfs::try_dup(parent->files[i]);
            if (!held) return false;
            publish_slot(p, i, held, 0);
        }
    } else {
        vfs::File* console = vfs::open_console();
        if (!console) return false;
        publish_slot(p, 0, console, 0);
        for (uint32_t i = 1; i < 3; ++i) {
            vfs::File* held = vfs::try_dup(console);
            if (!held) return false;
            publish_slot(p, i, held, 0);
        }
    }
    p->cwd = vfs::cwd_retain();
    return true;
}

const char* base_name(const char* path) {
    const char* base = path;
    for (const char* c = path; *c; ++c)
        if (*c == '/') base = c + 1;
    return base;
}


// g_lock held. Fixes the exit code (first one wins) and ends every thread of p except the caller.
void terminate_locked(Process* p, int64_t code) {
    if (p->state == State::Exited) return;
    if (!p->exiting) {
        p->exiting = true;
        p->exit_code = code;
    }
    // Collect first (the scheduler lock is held inside for_each_thread), then interrupt.
    // The threads cannot be freed meanwhile: thread_freed needs g_lock, which we hold.
    sched::Thread* list[kMaxThreads + 1];
    struct Ctx {
        sched::Thread** list;
        uint32_t n;
        sched::Thread* self;
    } ctx{list, 0, sched::current()};
    sched::for_each_thread(p, [](sched::Thread* t, void* c) {
        auto* x = static_cast<Ctx*>(c);
        if (t != x->self && x->n < kMaxThreads + 1) x->list[x->n++] = t;
    }, &ctx);
    for (uint32_t i = 0; i < ctx.n; ++i) sched::interrupt(list[i]);
}

}  // namespace detail
using namespace detail;

// ---------------------------------------------------------------- processes

Process* current() {
    sched::Thread* t = sched::current();
    return t ? t->process : nullptr;
}

int64_t spawn(const char* name, const char* args, bool detached) {
    if (!name || !*name) return kErrBadArgument;
    if (!arch::user_mode_available()) return kErrNoSyscall;
    // A bare name is a program in /bin; anything with a slash is a path.
    char path[vfs::kMaxPath];
    bool has_slash = false;
    for (const char* c = name; *c; ++c) has_slash |= *c == '/';
    if (has_slash) {
        str::copy(path, name, sizeof(path));
    } else {
        if (str::length(name) > vfs::kMaxName) return kErrNotFound;
        str::copy(path, "/bin/", sizeof(path));
        str::copy(path + 5, name, sizeof(path) - 5);
    }
    uint8_t* image = nullptr;
    int64_t size = vfs::read_all(path, image, kMaxProgramSize);
    if (size == kErrIsDirectory || size == kErrNotSupported) return kErrBadExecutable;
    if (size < 0) return size;
    const char* program = base_name(path);
    ElfInfo elf;
    if (!valid_elf(image, uint64_t(size), elf)) {
        heap::free(image);
        return kErrBadExecutable;
    }

    auto* p = static_cast<Process*>(heap::alloc_zeroed(sizeof(Process)));
    if (!p) {
        heap::free(image);
        return kErrNoMemory;
    }
    if (!initialize_fd_subject(p)) {
        heap::free(image);
        heap::free(p);
        return kErrLimit;
    }
    Process* parent = current();
    p->pml4 = vmm::space_create();
    if (!p->pml4 || !inherit_files(p, parent)) {
        heap::free(image);
        release(p);
        return kErrNoMemory;
    }
    p->pml4_phys = pmm::virt_to_phys(p->pml4);
    StartInfo start{p, 0, 0, 0, 0};
    p->linux_abi = elf.linux_abi;
    bool loaded = load_image(p, image, elf, start) && load_interpreter(p, elf, start) &&
                  (elf.linux_abi ? build_linux_stack(p, path, args, elf, start) : build_stack(p, program, args, start));
    heap::free(image);
    if (!loaded) {
        release(p);
        return kErrNoMemory;
    }
    p->alloc_next = kUserAllocBase;
    copy_name(p->name, program);
    p->parent = parent ? parent->pid : 0;
    p->detached = detached;
    p->started_ms = time::uptime_ms();
    p->threads = 1;
    init_clean_fpu();

    {
        sync::ScopedLock guard(g_lock);
        p->pid = g_next_pid++;
        p->next = g_processes;
        g_processes = p;
        ++g_count;
    }
    uint32_t pid = p->pid;
    uint32_t tid = start_thread(p, start);
    if (!tid) {
        {
            sync::ScopedLock guard(g_lock);
            unlink_locked(p);
        }
        release(p);
        return kErrNoMemory;
    }
    p->thread_id = tid;  // informational; the thread may already be running (or gone, if detached)
    return pid;
}

// ---------------------------------------------------------------- fork, exec, wait (the Linux layer's)

namespace {

struct ForkStart {
    SyscallFrame frame;
    uint64_t fs_base;
};

void fork_main(uint64_t arg) {
    auto* s = reinterpret_cast<ForkStart*>(arg);
    SyscallFrame frame = s->frame;
    sched::Thread* t = sched::current();
    t->fs_base = s->fs_base;
#if !NEKO_HOSTED
    __asm__ volatile("wrmsr" : : "c"(0xC0000100u), "a"(uint32_t(s->fs_base)), "d"(uint32_t(s->fs_base >> 32)));
#endif
    heap::free(s);
    check_killed();
    __asm__ volatile("fxrstor %0" : : "m"(g_clean_fpu));
    neko_enter_user_frame(&frame);
}

}  // namespace

// Map transactions and fork/exec can sleep, unlike low-level slot lookup.
// Never take the transaction mutex from an IRQ or other atomic context.
namespace {
Process* mapping_current() {
    Process* p = fd_current();
    if (!p) return nullptr;
    cpu::InterruptGuard irq;
    return (irq.flags & (1u << 9)) ? p : nullptr;
}
}

int64_t fork_current(const SyscallFrame* f, uint64_t stack, bool vfork) {
    Process* parent = mapping_current();
    if (!parent) return kErrBadArgument;
    auto* p = static_cast<Process*>(heap::alloc_zeroed(sizeof(Process)));
    auto* start = static_cast<ForkStart*>(heap::alloc(sizeof(ForkStart)));
    if (!p || !start) {
        heap::free(p);
        heap::free(start);
        return kErrNoMemory;
    }
    if (!initialize_fd_subject(p)) {
        heap::free(p);
        heap::free(start);
        return kErrLimit;
    }
    p->pml4 = vmm::space_create();
    if (!p->pml4) {
        heap::free(p);
        heap::free(start);
        return kErrNoMemory;
    }
    p->pml4_phys = pmm::virt_to_phys(p->pml4);
    int64_t inherited = 0;
    {
        // Hold the transaction from owner snapshot through full PTE copy.
        // Parent unmap or an incomplete mmap cannot race this fork.
        sync::MutexGuard transaction(parent->mapping_lock);
        {
            sync::ScopedLock guard(parent->lock);
            for (uint32_t i = 0; i < kMaxFiles; ++i) {
                if (!parent->files[i]) continue;
                vfs::File* held = vfs::try_dup(parent->files[i]);
                if (!held) { inherited = kErrLimit; break; }
                publish_slot(p, i, held, parent->fd_flags[i], parent->sockets[i], parent->dir_index[i]);
            }
            p->alloc_next = parent->alloc_next;
            mem::copy(p->holes, parent->holes, sizeof(p->holes));
            p->hole_count = parent->hole_count;
            p->brk_start = parent->brk_start;
            p->brk_end = parent->brk_end;
            if (parent->map_count > kMaxMappings) panic("proc: Shared mapping count overflow");
            for (uint32_t i = 0; inherited == 0 && i < parent->map_count; ++i) {
                const auto& source = parent->maps[i];
                vfs::File* held = nullptr;
                inherited = vfs::clone_mapping(source.file, held);
                if (inherited < 0) break;
                p->maps[p->map_count++] = {source.start, source.size, held};
            }
        }
        if (inherited == 0) {
            const int64_t copied = vmm::space_copy(parent->pml4, p->pml4, p->maps, p->map_count);
            if (copied < 0) inherited = copied;
            else p->user_pages = uint64_t(copied); // actual private leaves, not mutable parent statistic
        }
    }
    if (inherited < 0) {
        release(p); // inactive copied PTEs gone before mapping lease drop
        heap::free(start);
        return inherited;
    }
    p->cwd = vfs::cwd_retain();
    mem::copy(p->name, parent->name, sizeof(p->name));
    mem::copy(p->sig_handlers, parent->sig_handlers, sizeof(p->sig_handlers));
    mem::copy(p->linux_actions, parent->linux_actions, sizeof(p->linux_actions));
    p->sig_entry = parent->sig_entry;
    p->linux_abi = parent->linux_abi;
    p->umask = parent->umask;
    mem::copy(p->exe, parent->exe, sizeof(p->exe));
    p->parent = parent->pid;
    p->started_ms = time::uptime_ms();
    p->threads = 1;
    sync::Semaphore done{};
    if (vfork) p->vfork_wake = &done;

    start->frame = *f;
    start->frame.rax = 0;
    if (stack) start->frame.rsp = stack;
    start->fs_base = sched::current()->fs_base;
    init_clean_fpu();
    {
        sync::ScopedLock guard(g_lock);
        p->pid = g_next_pid++;
        p->next = g_processes;
        g_processes = p;
        ++g_count;
    }
    uint32_t pid = p->pid;
    uint32_t tid = sched::spawn_for(p, reinterpret_cast<const char*>(p->name), &fork_main, reinterpret_cast<uint64_t>(start));
    if (!tid) {
        heap::free(start);
        {
            sync::ScopedLock guard(g_lock);
            unlink_locked(p);
        }
        release(p);
        return kErrNoMemory;
    }
    p->thread_id = tid;
    if (vfork) done.wait();  // until the child execs or exits: it may be using our stack
    return pid;
}

int64_t exec_current(SyscallFrame* f, const char* path, const char* const* argv, uint32_t argc, const char* const* envp,
                     uint32_t envc) {
    Process* p = mapping_current();
    if (!p) return kErrBadArgument;
    {
        sync::ScopedLock guard(g_lock);
        if (p->threads > 1) return kErrBusy;  // other threads would have to be ended first: not supported yet
    }
    {
        sync::ScopedLock guard(p->lock);
        if (!p->fd_image || p->fd_image == UINT64_MAX) return kErrLimit;
    }
    uint8_t* image = nullptr;
    int64_t size = vfs::read_all(path, image, kMaxProgramSize);
    if (size == kErrIsDirectory || size == kErrNotSupported) return kErrBadExecutable;
    if (size < 0) return size;
    ElfInfo elf;
    if (!valid_elf(image, uint64_t(size), elf)) {
        heap::free(image);
        return kErrBadExecutable;
    }
    auto* a = static_cast<ArgBlock*>(heap::alloc_zeroed(sizeof(ArgBlock)));
    if (!a) {
        heap::free(image);
        return kErrNoMemory;
    }
    bool ok = true;
    for (uint32_t i = 0; ok && i < argc; ++i) {  // add() places string n at argc + envc: count as we go
        ok = a->add(argv[i], str::length(argv[i]));
        ++a->argc;
    }
    for (uint32_t i = 0; ok && i < envc; ++i) {
        ok = a->add(envp[i], str::length(envp[i]));
        ++a->envc;
    }
    if (!ok) {
        heap::free(a);
        heap::free(image);
        return kErrLimit;
    }

    // Build the image in a genuinely unpublished scratch root. Loading can
    // sleep/preempt; never expose new CR3 to the scheduler until commit.
    void* storage = heap::alloc(sizeof(Process));
    auto* candidate = storage ? new (storage) Process{} : nullptr;
    if (candidate) candidate->pml4 = vmm::space_create();
    StartInfo start{p, 0, 0, 0, 0};
    bool loaded = candidate && candidate->pml4 && load_image(candidate, image, elf, start) &&
                  load_interpreter(candidate, elf, start);
    if (loaded && elf.linux_abi) {
        loaded = build_linux_stack_from(candidate, path, *a, elf, start);
    } else if (loaded) {  // a Nekotia program: its arguments as one string
        char args[512];
        uint64_t n = 0;
        for (uint32_t i = 1; i < argc && n + 2 < sizeof(args); ++i) {
            if (i > 1) args[n++] = ' ';
            for (const char* c = argv[i]; *c && n + 1 < sizeof(args); ++c) args[n++] = *c;
        }
        args[n] = 0;
        loaded = build_stack(candidate, base_name(path), args, start);
    }
    heap::free(a);
    heap::free(image);
    if (!loaded) {
        if (candidate) {
            vmm::space_destroy(candidate->pml4);
            candidate->~Process();
            heap::free(candidate);
        }
        return kErrNoMemory; // old root, maps, FDs, identity and image unchanged
    }

    vfs::File* to_close[kMaxFiles];
    vfs::File* old_mappings[kMaxMappings];
    uint32_t closing = 0, mapping_count = 0;
    {
        sync::MutexGuard transaction(p->mapping_lock);
        uint64_t* old_pml4;
        {
            sync::ScopedLock guard(p->lock);
            old_pml4 = p->pml4;
            p->pml4 = candidate->pml4;
            p->pml4_phys = pmm::virt_to_phys(p->pml4);
            p->user_pages = candidate->user_pages;
            p->alloc_next = kUserAllocBase;
            p->brk_start = candidate->brk_start;
            p->brk_end = candidate->brk_end;
            candidate->pml4 = nullptr;
#if !NEKO_HOSTED
            // Publication and CR3 switch on the same CPU with IF masked
            // by the Process lock. Exec admits only a single live thread.
            __asm__ volatile("mov %0, %%cr3" : : "r"(p->pml4_phys) : "memory");
#endif
        }
        vmm::space_destroy(old_pml4); // inactive on all CPUs before owners drop
        {
            sync::ScopedLock guard(p->lock);
            for (uint32_t i = 0; i < p->map_count; ++i) {
                old_mappings[mapping_count++] = p->maps[i].file;
                p->maps[i] = {};
            }
            p->map_count = 0;
            p->hole_count = 0;
            for (uint32_t i = 0; i < kMaxFiles; ++i) {
                // Unpublished descriptors never survive image replacement,
                // including reservations without an active caller anymore.
                if (p->fd_pending[i]) to_close[closing++] = cancel_pending_slot(p, i);
                else if (p->files[i] && (p->fd_flags[i] & sys::kFdCloexec))
                    to_close[closing++] = clear_slot(p, i);
                p->dir_index[i] = 0;
            }
            ++p->fd_image;  // image identity changes only on committed exec
        }
    }
    candidate->~Process();
    heap::free(candidate);
    for (uint32_t i = 0; i < mapping_count; ++i) vfs::release_mapping(old_mappings[i]);
    for (uint32_t i = 0; i < closing; ++i) vfs::close(to_close[i]);
    for (uint32_t s = 0; s <= kMaxSignal; ++s) {
        if (p->sig_handlers[s] != 1) p->sig_handlers[s] = 0;  // handlers go, "ignore" stays
        if (p->linux_actions[s][0] != 1) p->linux_actions[s][0] = 0;
    }
    p->sig_entry = 0;
    p->linux_abi = elf.linux_abi;
    copy_name(p->name, base_name(path));
    str::copy(p->exe, path, sizeof(p->exe));
    sched::Thread* t = sched::current();
    t->fs_base = 0;
    t->clear_tid = 0;

    // Into the new program: every register cleared (rdi/rsi = argc/argv for Nekotia programs), a clean FPU.
    mem::set(f, 0, sizeof(uint64_t) * 15);
    f->rip = start.rip;
    f->rsp = start.rsp;
    f->rdi = start.arg0;
    f->rsi = start.arg1;
    f->rflags = 0x202;
    init_clean_fpu();
    mem::copy(reinterpret_cast<uint8_t*>(f) - 512, g_clean_fpu, 512);  // the FPU image syscall.S restores
    if (sync::Semaphore* w = p->vfork_wake) {
        p->vfork_wake = nullptr;
        w->signal();
    }
    return 0;
}

int64_t wait_child(int64_t pid, bool nohang, int64_t& code) {
    Process* me = current();
    for (;;) {
        Process* done = nullptr;
        bool any = false;
        {
            sync::ScopedLock guard(g_lock);
            for (Process* q = g_processes; q; q = q->next) {
                if (q->parent != me->pid || q->detached || q->waited) continue;
                if (pid > 0 && q->pid != uint32_t(pid)) continue;
                any = true;
                if (q->state == State::Exited) {
                    done = q;
                    break;
                }
            }
            if (done) {
                unlink_locked(done);
                code = done->exit_code;
            }
        }
        if (done) {
            int64_t id = done->pid;
            heap::free(done);
            return id;
        }
        if (!any) return kErrNotChild;
        if (nohang) return 0;
        if (me->child_event.wait_for(200) < 0) return kErrInterrupted;  // a child exiting signals it
    }
}

int64_t wait(uint32_t pid) {
    Process* me = current();
    uint32_t caller = me ? me->pid : 0;
    Process* p;
    bool took_console = false;
    {
        sync::ScopedLock guard(g_lock);
        p = find_locked(pid);
        if (!p) return kErrNotFound;
        if (p->parent != caller || p->detached || p->waited) return kErrNotChild;
        p->waited = true;
        if (g_foreground == caller && p->state == State::Running) {  // the console goes to the child
            g_foreground = pid;
            took_console = true;
        }
    }
    bool done = me ? p->exited.wait_interruptible() : (p->exited.wait(), true);
    Process* to_free = nullptr;
    int64_t code = kErrInterrupted;
    {
        sync::ScopedLock guard(g_lock);
        if (took_console && g_foreground == pid) g_foreground = caller;
        if (done) {
            unlink_locked(p);
            code = p->exit_code;
            to_free = p;
        } else if (!sched::killed()) {  // a signal cut the wait short: the child stays ours, wait() may be retried
            p->waited = false;
        } else if (p->state == State::Exited) {  // we are being killed; the child is gone too
            unlink_locked(p);
            to_free = p;
        } else {  // we are being killed: nobody will collect the child now
            p->waited = false;
            p->detached = true;
            p->parent = 0;
        }
    }
    if (to_free) heap::free(to_free);
    return code;
}

void check_killed() {
    if (sched::killed()) sched::exit();
}

}  // namespace neko::proc

namespace neko::sched {
// Waits that a kill or a signal must cut short re-check this after publishing themselves (no lost wake-up).
bool interrupt_pending(Thread* t) {
    if (__atomic_load_n(&t->kill_pending, __ATOMIC_SEQ_CST)) return true;
    proc::Process* p = t->process;
    return p && (__atomic_load_n(&p->sig_pending, __ATOMIC_SEQ_CST) & ~t->sig_blocked) != 0;
}
}  // namespace neko::sched

namespace neko::proc {

void exit_current(int64_t code) {
    Process* p = current();
    if (!p) panic("proc::exit_current called from a kernel thread");
    {
        sync::ScopedLock guard(g_lock);
        terminate_locked(p, code);
    }
    sched::exit();
}

int64_t kill(uint32_t pid, int64_t code) {
    sync::ScopedLock guard(g_lock);
    Process* p = find_locked(pid);
    if (!p || p->state == State::Exited) return kErrNotFound;
    terminate_locked(p, code);
    if (p == current()) __atomic_store_n(&sched::current()->kill_pending, true, __ATOMIC_SEQ_CST);
    return 0;
}

bool interrupt_foreground() {
    uint32_t fg = __atomic_load_n(&g_foreground, __ATOMIC_ACQUIRE);
    return fg != 0 && signal(fg, kSigInt) == 0;   // default action: exit code 130, as before
}

int64_t signal(uint32_t pid, uint32_t sig) {
    if (sig == 0 || sig > kMaxSignal) return kErrBadArgument;
    if (sig == kSigKill) return kill(pid, kExitKilled);
    sync::ScopedLock guard(g_lock);
    Process* p = find_locked(pid);
    if (!p || p->state == State::Exited || p->exiting) return kErrNotFound;
    uint64_t handler = p->sig_handlers[sig];
    if (handler == 1 || (handler == 0 && sig == kSigChld)) return 0;  // ignored
    if (handler == 0) {   // default: the process ends with 128 + sig (no need to reach ring 3 first)
        terminate_locked(p, kKilledBase + sig);
        if (p == current()) __atomic_store_n(&sched::current()->kill_pending, true, __ATOMIC_SEQ_CST);
        return 0;
    }
    __atomic_or_fetch(&p->sig_pending, 1u << sig, __ATOMIC_ACQ_REL);
    // Wake its threads out of blocking calls (they return kErrInterrupted) so one of them runs the handler.
    sched::Thread* list[kMaxThreads + 1];
    struct Ctx {
        sched::Thread** list;
        uint32_t n;
    } ctx{list, 0};
    sched::for_each_thread(p, [](sched::Thread* t, void* c) {
        auto* x = static_cast<Ctx*>(c);
        if (x->n < kMaxThreads + 1) x->list[x->n++] = t;
    }, &ctx);
    for (uint32_t i = 0; i < ctx.n; ++i) sched::poke(list[i]);
    return 0;
}

namespace sig {

// Rewrites the frame of the thread about to return to ring 3 so that it enters the runtime's signal
// trampoline with (sig, handler), the interrupted context saved on its stack. True when it did.
template <typename Frame>
bool deliver(Frame* f) {
    Process* p = current();
    sched::Thread* t = sched::current();
    if (!p || !t) return false;
    for (;;) {
        uint32_t pending = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~t->sig_blocked;
        if (!pending) return false;
        uint32_t sig = uint32_t(__builtin_ctz(pending));
        if (!(__atomic_fetch_and(&p->sig_pending, ~(1u << sig), __ATOMIC_ACQ_REL) & (1u << sig))) continue;  // another thread took it
        uint64_t handler = p->sig_handlers[sig];
        if (p->linux_abi) {
            // Linux defaults: SIGCHLD, SIGCONT, SIGURG, SIGWINCH are ignored; stop signals too (no job control).
            bool ignored_by_default = sig == kSigChld || sig == 18 || sig == 19 || sig == 20 || sig == 21 || sig == 22 ||
                                      sig == 23 || sig == 28;
            if (handler == 1 || (handler == 0 && ignored_by_default)) continue;
            if (handler == 0) exit_current(kKilledBase + sig);
            if (!linux::deliver(f, sig)) exit_current(kKilledBase + kSigSegv);
            return true;
        }
        if (handler == 1 || (handler == 0 && sig == kSigChld)) continue;
        if (handler == 0 || !p->sig_entry) exit_current(kKilledBase + sig);
        SigContext ctx{f->r15, f->r14, f->r13, f->r12, f->r11, f->r10, f->r9, f->r8,
                       f->rbp, f->rdi, f->rsi, f->rdx, f->rcx, f->rbx, f->rax,
                       f->rip, f->rflags, f->rsp, sig, t->sig_blocked};
        uint64_t at = ((f->rsp - 128 - sizeof(SigContext)) & ~15ull);  // below the red zone, 16-aligned
        if (!copy_to_user(reinterpret_cast<void*>(at), &ctx, sizeof(ctx))) exit_current(kKilledBase + kSigSegv);
        t->sig_blocked |= 1u << sig;  // not again until this handler returns
        f->rip = p->sig_entry;
        f->rsp = at;
        f->rdi = sig;
        f->rsi = handler;
        return true;
    }
}

int64_t sys_sigaction(uint64_t sig, uint64_t handler, uint64_t entry) {
    Process* p = current();
    if (sig == 0 || sig > kMaxSignal || sig == kSigKill || handler >= kUserEnd || entry >= kUserEnd) return kErrBadArgument;
    sync::ScopedLock guard(g_lock);
    uint64_t old = p->sig_handlers[sig];
    p->sig_handlers[sig] = handler;
    if (entry) p->sig_entry = entry;
    return int64_t(old);
}

// Restores what deliver saved; returns false (the process is ended) when the context is unreadable.
bool sys_sigreturn(SyscallFrame* f) {
    SigContext ctx;
    if (!copy_from_user(&ctx, reinterpret_cast<void*>(f->rsp), sizeof(ctx)) || ctx.rip >= kUserEnd || ctx.rsp >= kUserEnd)
        exit_current(kKilledBase + kSigSegv);
    f->r15 = ctx.r15, f->r14 = ctx.r14, f->r13 = ctx.r13, f->r12 = ctx.r12, f->r11 = ctx.r11, f->r10 = ctx.r10;
    f->r9 = ctx.r9, f->r8 = ctx.r8, f->rbp = ctx.rbp, f->rdi = ctx.rdi, f->rsi = ctx.rsi, f->rdx = ctx.rdx;
    f->rcx = ctx.rcx, f->rbx = ctx.rbx, f->rax = ctx.rax, f->rip = ctx.rip, f->rsp = ctx.rsp;
    // Only flags a program may change (arithmetic, direction, trap…), interrupts always on.
    f->rflags = (ctx.rflags & 0xDD5) | 0x202;
    sched::current()->sig_blocked = uint32_t(ctx.blocked);
    return true;
}

}  // namespace sig
using namespace sig;

void deliver_signals(crash::CpuState* f) { deliver(f); }

uint32_t foreground() { return g_foreground; }

void thread_freed(sched::Thread* t) {
    Process* p = t->process;
    {
        sync::ScopedLock guard(g_lock);
        if (--p->threads > 0) return;  // other threads still run
    }
    vmm::space_destroy(p->pml4);
    p->pml4 = nullptr;
    close_files(p);
    if (sync::Semaphore* w = p->vfork_wake) {  // a vfork child that exits without exec: the parent goes on
        p->vfork_wake = nullptr;
        w->signal();
    }
    bool free_now;
    {
        sync::ScopedLock guard(g_lock);
        p->state = State::Exited;
        if (!p->exiting) {  // the last thread ended without exit(): code 0
            p->exiting = true;
            p->exit_code = 0;
        }
        p->user_pages = 0;
        free_now = p->detached;
        if (free_now) unlink_locked(p);
        if (p->parent)
            for (Process* q = g_processes; q; q = q->next)
                if (q->pid == p->parent) q->child_event.signal();  // wait4(-1) looks again
        // Children nobody will wait for any more: running ones are freed when they exit,
        // finished ones right now (below).
        for (Process* q = g_processes; q; q = q->next) {
            if (q->parent != p->pid || q->waited) continue;
            q->parent = 0;
            q->detached = true;
        }
    }
    for (;;) {  // reap orphans that had already exited
        Process* z = nullptr;
        {
            sync::ScopedLock guard(g_lock);
            for (Process* q = g_processes; q; q = q->next)
                if (q->detached && q->state == State::Exited) z = q;
            if (z) unlink_locked(z);
        }
        if (!z) break;
        heap::free(z);
    }
    if (free_now) heap::free(p);
    else p->exited.signal();
}

uint32_t count() { return g_count; }

bool info(uint32_t index, ProcessInfo& out) {
    sync::ScopedLock guard(g_lock);
    Process* p = g_processes;
    for (uint32_t i = 0; p && i < index; ++i) p = p->next;
    if (!p) return false;
    out.pid = p->pid;
    out.parent = p->parent;
    out.thread_id = p->thread_id;
    out.state = p->state;
    mem::copy(out.name, p->name, sizeof(out.name));
    out.memory_kib = p->user_pages * (kPage / 1024);
    out.uptime_ms = time::uptime_ms() - p->started_ms;
    out.threads = p->threads;
    return true;
}

// ---------------------------------------------------------------- CPU exceptions in ring 3

void set_fault_reports(bool on) { g_report_faults = on; }

void user_exception(const crash::CpuState* f) {
    Process* p = current();
    if (!p) panic("user-mode exception without a process");
    int64_t code = kKilledBase + int64_t(f->vector);
    if (!g_report_faults) exit_current(code);
    const char* what;
    switch (f->vector) {
        case 0: what = "System.DivideByZeroException"; break;
        case 3: what = "System.Diagnostics.Debugger.Break (int3)"; break;
        case 6: what = "System.InvalidProgramException (invalid instruction)"; break;
        case 13: what = "System.AccessViolationException (general protection: privileged instruction or bad address)"; break;
        case 14: what = cpu::read_cr2() < 0x10000 ? "System.NullReferenceException" : "System.AccessViolationException"; break;
        case 16:
        case 19: what = "System.ArithmeticException (floating point)"; break;
        default: what = "CPU exception"; break;
    }
    term::write("\x1b[91m[neko] ");
    term::write(reinterpret_cast<const char*>(p->name));
    term::write(" (pid ");
    term::write_udec(p->pid);
    term::write(", thread ");
    term::write_udec(sched::current_id());
    term::write("): ");
    term::write(what);
    term::write("\x1b[0m\n       ");
    if (f->vector == 14) {
        bool present = f->error_code & 1, write = f->error_code & 2, fetch = f->error_code & 16;
        term::write(fetch ? "instruction fetch from" : write ? "write to" : "read from");
        term::write(present ? " a protected page at " : " an unmapped page at ");
        term::write_hex(cpu::read_cr2());
        term::write(", ");
    }
    term::write("rip ");
    term::write_hex(f->rip);
    term::write(" — process terminated, exit code ");
    term::write_udec(uint64_t(code));
    term::write("\n");
    exit_current(code);
}

// ---------------------------------------------------------------- user memory

bool register_syscall(uint32_t number, SyscallHandler handler) {
    if (number < kFirstFreeSyscall) return false;  // runtime-owned
    if (number >= kMaxSyscalls || !handler || g_syscalls[number]) return false;
    g_syscalls[number] = handler;
    return true;
}

namespace {
uint64_t g_demand_faults = 0;

// Reserved-but-untouched pages in [address, address + length) are mapped now (a system call is about to
// use them, like the program would).
void populate(Process* p, uint64_t address, uint64_t length) {
    if (length == 0 || address + length < address || address + length > kUserEnd) return;
    for (uint64_t v = address & ~(kPage - 1); v < address + length; v += kPage)
        if (vmm::space_translate(p->pml4, v) == ~0ull) demand_page(v);
}

bool reserved(Process* p, uint64_t v) {
    if (v >= kUserStackTop - kUserStackSize && v < kUserStackTop) return true;
    if (v >= p->brk_start && v < mem::align_up(p->brk_end, kPage)) return true;  // Linux brk heap
    if (v < kUserAllocBase || v >= p->alloc_next) return false;
    for (uint32_t i = 0; i < p->hole_count; ++i)
        if (v >= p->holes[i].start && v < p->holes[i].start + p->holes[i].size) return false;  // given back
    return true;
}
}  // namespace

bool demand_page(uint64_t address) {
    Process* p = current();
    if (!p || address >= kUserEnd) return false;
    uint64_t v = address & ~(kPage - 1);
    sync::ScopedLock guard(p->lock);  // two threads touching the same page: one maps it
    if (!reserved(p, v)) return false;
    if (vmm::space_translate(p->pml4, v) != ~0ull) return true;  // mapped meanwhile
    void* frame = pmm::user_backing::allocate();
    if (!frame) return false;  // out of memory: the access faults (the process ends with 142)
    if (!vmm::space_map(p->pml4, v, pmm::virt_to_phys(frame), vmm::PageFlags::Write)) {
        pmm::free_page(frame);
        return false;
    }
    ++p->user_pages;
    __atomic_add_fetch(&g_demand_faults, 1, __ATOMIC_RELAXED);
    return true;
}

uint64_t demand_faults() { return g_demand_faults; }

bool check_read(const void* address, uint64_t length) {
    Process* p = current();
    if (!p) return false;
    populate(p, reinterpret_cast<uint64_t>(address), length);
    return vmm::space_check(p->pml4, reinterpret_cast<uint64_t>(address), length, false);
}

bool check_write(const void* address, uint64_t length) {
    Process* p = current();
    if (!p) return false;
    populate(p, reinterpret_cast<uint64_t>(address), length);
    return vmm::space_check(p->pml4, reinterpret_cast<uint64_t>(address), length, true);
}

namespace {
bool user_range(const void* address, uint64_t length) {
    auto a = reinterpret_cast<uint64_t>(address);
    return current() && a + length >= a && a + length <= kUserEnd;
}
}  // namespace

bool copy_from_user(void* dst, const void* user_src, uint64_t length) {
    if (length == 0) return true;
    return user_range(user_src, length) && neko_user_copy(dst, user_src, length) == 0;
}

bool copy_to_user(void* user_dst, const void* src, uint64_t length) {
    if (length == 0) return true;
    return user_range(user_dst, length) && neko_user_copy(user_dst, src, length) == 0;
}

int64_t copy_string(const void* user, char* out, uint64_t capacity) {
    auto* s = static_cast<const char*>(user);
    for (uint64_t i = 0; i < capacity; ++i) {
        if (!copy_from_user(&out[i], s + i, 1)) return kErrBadAddress;
        if (!out[i]) return int64_t(i);
    }
    return kErrBadArgument;  // too long
}

// ---------------------------------------------------------------- system calls

FdRef::~FdRef() { reset(); }

void FdRef::reset() {
    vfs::File* held = file;
    file = nullptr;
    subject = image = generation = 0;
    fd = 0;
    vfs::close(held);
}

void FdRef::take_from(FdRef& source) {
    if (&source == this) return;
    reset();
    file = source.file;
    subject = source.subject;
    image = source.image;
    generation = source.generation;
    fd = source.fd;
    source.file = nullptr;
    source.subject = source.image = source.generation = 0;
    source.fd = 0;
}

// A hard interrupt may interrupt any process. Its bookkeeping Thread
// is not an authenticated current-process caller. IF-off thread context
// is distinct and remains valid for these bounded slot transactions.
Process* fd_current() {
    if (!sched::running() || exc::state()->irq_depth) return nullptr;
    return current();
}

FdReservation::~FdReservation() { abort(); }

int64_t FdReservation::reserve(vfs::File* const* files, uint32_t count, uint8_t flags,
                               bool partial, const Process::LinuxSocket* sockets) {
    if (count > kMaxFiles || (!files && count)) return kErrBadArgument;
    int64_t result = kErrBadArgument;
    uint32_t retained = 0;
    Process* p = fd_current();
    bool valid = p && !count_ && !(flags & ~(sys::kFdNonBlock | sys::kFdCloexec));
    for (uint32_t i = 0; valid && i < count; ++i) valid = files[i] != nullptr;
    if (valid && count) {
        sync::ScopedLock guard(p->lock);
        uint32_t available = 0;
        for (uint32_t i = 0; i < kMaxFiles && available < count; ++i)
            if (slot_free(p, i)) slots_[available++].fd = i;
        uint32_t selected = partial ? available : count;
        if (!available || selected > available) result = kErrTooManyFiles;
        else if (!slot_can_publish(p, selected)) result = kErrLimit;
        else {
            subject_ = p->fd_subject;
            image_ = p->fd_image;
            // A fresh tag is consumed now, even if user copying fails
            // later. Commit itself requires no new identity allocation.
            for (uint32_t i = 0; i < selected; ++i) {
                uint32_t fd = slots_[i].fd;
                stage_slot(p, fd, flags, sockets ? sockets[i] : Process::LinuxSocket{});
                p->fd_pending[fd] = files[i];
                slots_[i].generation = p->fd_generation[fd];
            }
            count_ = retained = selected;
            result = selected;
        }
    } else if (valid) result = 0;
    // References not transferred into the protected table are consumed
    // outside the process lock, where real release callbacks may run.
    for (uint32_t i = retained; i < count; ++i) vfs::close(files[i]);
    return result;
}

int64_t FdReservation::commit() {
    if (!count_) return 0;
    Process* p = fd_current();
    if (!p) return kErrBadFd;
    sync::ScopedLock guard(p->lock);
    if (sched::killed()) return kErrInterrupted;
    if (p->fd_subject != subject_ || p->fd_image != image_) return kErrBadFd;
    for (uint32_t i = 0; i < count_; ++i) {
        const auto& s = slots_[i];
        if (s.fd >= kMaxFiles || !p->fd_pending[s.fd] || p->files[s.fd] ||
            p->fd_generation[s.fd] != s.generation) return kErrBadFd;
    }
    for (uint32_t i = 0; i < count_; ++i) {
        uint32_t fd = slots_[i].fd;
        p->files[fd] = p->fd_pending[fd];
        p->fd_pending[fd] = nullptr;
    }
    subject_ = image_ = 0;
    count_ = 0;
    return 0;
}

void FdReservation::abort() {
    if (!count_) return;
    vfs::File* release[kMaxFiles];
    uint32_t n = 0;
    Process* p = fd_current();
    if (p) {
        sync::ScopedLock guard(p->lock);
        if (p->fd_subject == subject_ && p->fd_image == image_) {
            for (uint32_t i = 0; i < count_; ++i) {
                const auto& s = slots_[i];
                if (s.fd < kMaxFiles && p->fd_pending[s.fd] && !p->files[s.fd] &&
                    p->fd_generation[s.fd] == s.generation)
                    release[n++] = cancel_pending_slot(p, s.fd);
            }
        }
    }
    // No Process pointer is retained. Committed exec/exit has already
    // canceled its old pending File refs; no stale token may affect them.
    subject_ = image_ = 0;
    count_ = 0;
    for (uint32_t i = 0; i < n; ++i) vfs::close(release[i]);
}

bool fd_acquire(uint64_t fd, FdRef& out) {
    Process* p = fd_current();
    if (!p || fd >= kMaxFiles || out.file) return false;
    sync::ScopedLock guard(p->lock);
    if (!p->fd_subject || !p->fd_image || !p->fd_generation[fd]) return false;
    vfs::File* held = vfs::try_dup(p->files[fd]);
    if (!held) return false;
    record_ref_locked(p, uint32_t(fd), held, out);
    return true;
}

bool fd_matches_current(const FdRef& ref) {
    Process* p = fd_current();
    if (!p) return false;
    sync::ScopedLock guard(p->lock);
    return ref_matches_locked(p, ref);
}

int64_t fd_close_exact(const FdRef& ref) {
    Process* p = fd_current();
    if (!p) return kErrBadFd;
    vfs::File* old;
    {
        sync::ScopedLock guard(p->lock);
        if (!ref_matches_locked(p, ref)) return kErrBadFd;
        old = clear_slot(p, ref.fd);
    }
    vfs::close(old);
    return 0;
}

int64_t fd_dup_cloexec(const FdRef& source, FdRef& out) {
    Process* p = fd_current();
    if (!p || out.file) return kErrBadArgument;
    sync::ScopedLock guard(p->lock);
    if (!ref_matches_locked(p, source)) return kErrBadFd;
    if (!slot_can_publish(p)) return kErrLimit;
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        if (!slot_free(p, i)) continue;
        // One reference for the slot and one for the exact handle; never
        // publish if either checked acquisition failed.
        vfs::File* slot = vfs::try_dup(source.file);
        if (!slot) return kErrLimit;
        vfs::File* held = vfs::try_dup(slot);
        if (!held) {
            // Source and existing slot refs still keep File live: this
            // decrement cannot run a release callback under process lock.
            vfs::close(slot);
            return kErrLimit;
        }
        publish_slot(p, i, slot, sys::kFdCloexec, p->sockets[source.fd]);
        record_ref_locked(p, i, held, out);
        return i;
    }
    return kErrTooManyFiles;
}

namespace {
struct FdFixture {
    FdRef normal, cloexec;
    uint32_t refs = 1;
};
sync::SpinLock fd_fixture_lock;
FdFixture* fd_fixture = nullptr;

void drop_fd_fixture(FdFixture* fixture) {
    if (!fixture || __atomic_sub_fetch(&fixture->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    fixture->~FdFixture();
    heap::free(fixture);
}

void retire_fd_fixture(uint64_t subject, const FdFixture* expected) {
    FdFixture* removed = nullptr;
    {
        sync::ScopedLock guard(fd_fixture_lock);
        if (fd_fixture && subject && fd_fixture->normal.subject == subject && (!expected || fd_fixture == expected)) {
            removed = fd_fixture;
            fd_fixture = nullptr;
        }
    }
    drop_fd_fixture(removed);
}

FdFixture* hold_fd_fixture() {
    sync::ScopedLock guard(fd_fixture_lock);
    if (!fd_fixture || __atomic_load_n(&fd_fixture->refs, __ATOMIC_RELAXED) == UINT32_MAX) return nullptr;
    __atomic_add_fetch(&fd_fixture->refs, 1, __ATOMIC_ACQ_REL);
    return fd_fixture;
}

bool fixture_flags(const FdRef& ref, uint8_t expected) {
    uint8_t flags = 0;
    return sys::fd_snapshot(ref, &flags, nullptr, nullptr) && flags == expected;
}

bool fixture_pair(FdRef& normal, FdRef& cloexec) {
    vfs::File* f = nullptr;
    if (vfs::open("/dev/null", vfs::kRead, f) < 0) return false;
    if (sys::install(f, 0, 0, {}, &normal) < 0) return false;
    if (fd_dup_cloexec(normal, cloexec) < 0 || !fixture_flags(normal, 0) ||
        !fixture_flags(cloexec, sys::kFdCloexec) || normal.fd == cloexec.fd ||
        normal.file != cloexec.file || normal.generation == cloexec.generation) {
        fd_close_exact(cloexec);
        fd_close_exact(normal);
        return false;
    }
    return true;
}

bool fixture_survivor(const FdRef& original, FdRef& live) {
    return fd_acquire(original.fd, live) && live.file == original.file &&
           live.subject == original.subject && live.generation == original.generation;
}
}

int64_t fd_diagnostic_check(uint64_t arg) {
    if (!sysinfo::integration_test_requested()) return kErrNotSupported;
    if (arg) return kErrBadArgument;
    if (!fd_current()) return kErrBadFd;
    FdRef normal, stale, replacement;
    if (!fixture_pair(normal, stale)) return kErrIo;
    bool ok = fd_close_exact(stale) == 0 && !fd_matches_current(stale) &&
              fd_close_exact(stale) == kErrBadFd;
    // New real CLOEXEC descriptor, normally the lowest freed slot. The
    // retained original File makes same-object numeric reuse an actual test.
    ok &= fd_dup_cloexec(normal, replacement) >= 0;
    ok &= replacement.fd == stale.fd && replacement.file == stale.file &&
          replacement.generation != stale.generation && fixture_flags(replacement, sys::kFdCloexec) &&
          !fd_matches_current(stale) && fd_close_exact(stale) == kErrBadFd;
    ok &= fd_matches_current(replacement) && fd_matches_current(normal);
    bool closed_replacement = fd_close_exact(replacement) == 0;
    bool closed_normal = fd_close_exact(normal) == 0;
    ok &= closed_replacement && closed_normal;
    return ok ? 1 : kErrIo;
}

int64_t fd_diagnostic_step(uint64_t operation) {
    if (!sysinfo::integration_test_requested()) return kErrNotSupported;
    if (operation > 5) return kErrBadArgument;
    Process* p = fd_current();
    if (!p) return kErrBadFd;
    if (!operation) {
        // Own harmless File only; never take a supplied numeric descriptor.
        // Allocate and publish outside the fixture lock; competing starts
        // roll back only their own matching ordinary descriptors.
        void* storage = heap::alloc(sizeof(FdFixture));
        if (!storage) return kErrNoMemory;
        auto* fresh = new (storage) FdFixture{};
        if (!fixture_pair(fresh->normal, fresh->cloexec)) {
            drop_fd_fixture(fresh);
            return kErrIo;
        }
        const int64_t packed = int64_t(fresh->normal.fd | (fresh->cloexec.fd << 8));
        bool installed = false;
        {
            sync::ScopedLock guard(fd_fixture_lock);
            if (!fd_fixture) { fd_fixture = fresh; installed = true; }
        }
        if (!installed) {
            fd_close_exact(fresh->cloexec);
            fd_close_exact(fresh->normal);
            drop_fd_fixture(fresh);
            return kErrBusy;
        }
        return packed;
    }
    FdFixture* fixture = hold_fd_fixture();
    if (!fixture) return kErrNotFound;
    const FdRef& normal = fixture->normal;
    const FdRef& cloexec = fixture->cloexec;
    bool owner = p->fd_subject == normal.subject;
    bool ok = false, retire = false;
    FdRef live, other;
    switch (operation) {
        case 1: // real fork: same Files inherited, different process identity
            if (!owner) {
                ok = fd_acquire(normal.fd, live) && fd_acquire(cloexec.fd, other) &&
                     live.file == normal.file && other.file == cloexec.file &&
                     live.subject == other.subject && live.subject != normal.subject &&
                     fixture_flags(live, 0) && fixture_flags(other, sys::kFdCloexec) &&
                     !fd_matches_current(normal) && !fd_matches_current(cloexec) &&
                     fd_close_exact(normal) == kErrBadFd && fd_close_exact(cloexec) == kErrBadFd;
            }
            break;
        case 2: // actual origin, including after a failed exec
            ok = owner && fixture_flags(normal, 0) && fixture_flags(cloexec, sys::kFdCloexec);
            break;
        case 3: // committed exec: same subject and surviving slot, new image
            if (owner && fixture_survivor(normal, live) && live.image != normal.image) {
                bool clo_retired = !fd_acquire(cloexec.fd, other) ||
                    other.generation != cloexec.generation;
                ok = clo_retired && fixture_flags(live, 0) &&
                     !fd_matches_current(normal) && !fd_matches_current(cloexec) &&
                     fd_close_exact(normal) == kErrBadFd && fd_close_exact(cloexec) == kErrBadFd;
                if (ok) { ok = fd_close_exact(live) == 0; retire = ok; }
            }
            break;
        case 4: // origin cancellation: never close an unrelated/reused slot
            if (owner) {
                if (fixture_survivor(normal, live)) fd_close_exact(live);
                if (fixture_survivor(cloexec, other)) fd_close_exact(other);
                ok = retire = true;
            }
            break;
        case 5: // guest actually republished same File into target via dup3
            if (owner && fixture_flags(normal, 0) && fd_acquire(cloexec.fd, other)) {
                ok = other.file == cloexec.file && other.subject == cloexec.subject &&
                     other.image == cloexec.image && other.generation != cloexec.generation &&
                     fixture_flags(other, sys::kFdCloexec) && !fd_matches_current(cloexec) &&
                     fd_close_exact(cloexec) == kErrBadFd;
                if (ok) {
                    bool target_closed = fd_close_exact(other) == 0;
                    bool source_closed = fd_close_exact(normal) == 0;
                    ok = target_closed && source_closed;
                    retire = ok;
                }
            }
            break;
    }
    if (retire) retire_fd_fixture(normal.subject, fixture);
    drop_fd_fixture(fixture);
    return ok ? 1 : kErrIo;
}

int64_t fd_reservation_diagnostic(uint64_t operation) {
    if (!sysinfo::integration_test_requested()) return kErrNotSupported;
    if (operation > 5) return kErrBadArgument;
    Process* p = fd_current();
    if (!p) return kErrBadFd;
    if (operation == 4) {
        // Fork/spawn allocate a fresh Process and copy only LIVE slots;
        // the guest also verifies reuse of the precise ordinary numbers.
        sync::ScopedLock guard(p->lock);
        return !p->fd_reservation_fixture ? 1 : kErrIo;
    }
    if (!operation) {
        uint64_t subject, image;
        {
            sync::ScopedLock guard(p->lock);
            if (p->fd_reservation_fixture) return kErrBusy;
            subject = p->fd_subject;
            image = p->fd_image;
        }
        void* storage = heap::alloc(sizeof(FdReservationFixture));
        if (!storage) return kErrNoMemory;
        auto* fresh = new (storage) FdReservationFixture{};
        vfs::File* files[2]{};
        int64_t result = vfs::open("/dev/null", vfs::kRead, files[0]);
        if (result >= 0) result = vfs::open("/dev/null", vfs::kRead, files[1]);
        if (result < 0) { vfs::close(files[0]); vfs::close(files[1]); }
        else result = fresh->reservation.reserve(files, 2, sys::kFdCloexec);
        if (result >= 0) {
            fresh->fds[0] = fresh->reservation.fd(0);
            fresh->fds[1] = fresh->reservation.fd(1);
            sync::ScopedLock guard(p->lock);
            const bool same = p->fd_subject == subject && p->fd_image == image &&
                fresh->fds[0] >= 0 && fresh->fds[1] >= 0 &&
                uint32_t(fresh->fds[0]) < kMaxFiles && uint32_t(fresh->fds[1]) < kMaxFiles &&
                p->fd_pending[fresh->fds[0]] == files[0] && p->fd_pending[fresh->fds[1]] == files[1];
            if (!p->fd_reservation_fixture && same) {
                fresh->subject = subject;
                fresh->image = image;
                p->fd_reservation_fixture = fresh;
                // Only ordinary reserved numbers; still invisible to every
                // live fd lookup. No generation, pointer or authority leaks.
                return fresh->fds[0] | (fresh->fds[1] << 8);
            }
            result = same ? kErrBusy : kErrBadFd;
        }
        fresh->~FdReservationFixture(); // exact cancellation of only this failed fixture
        heap::free(fresh);
        return result;
    }

    FdReservationFixture* fixture;
    bool same_image;
    {
        sync::ScopedLock guard(p->lock);
        fixture = p->fd_reservation_fixture;
        if (!fixture || fixture->subject != p->fd_subject) return kErrNotFound;
        if (fixture->busy) return kErrBusy;
        fixture->busy = true;
        same_image = fixture->image == p->fd_image;
    }
    bool retire = false;
    int64_t result = kErrBadArgument;
    if (operation == 1 && same_image) {
        // Check actual slot state under lock, not an invented status flag.
        sync::ScopedLock guard(p->lock);
        bool ok = fixture->reservation.size() == 2;
        for (uint32_t i = 0; i < 2 && ok; ++i) {
            int32_t fd = fixture->fds[i];
            ok = fd >= 0 && uint32_t(fd) < kMaxFiles && p->fd_pending[fd] && !p->files[fd] &&
                 p->fd_generation[fd] && p->fd_flags[fd] == sys::kFdCloexec;
        }
        result = ok ? 1 : kErrIo;
    } else if (operation == 2 && same_image) {
        // Prior test operation returned both harmless output numbers;
        // this explicitly commits the ordinary batch for guest fd checks.
        result = fixture->reservation.commit();
        if (!result) { result = 1; retire = true; }
    } else if (operation == 3 && same_image) {
        fixture->reservation.abort();
        retire = true;
        result = 1;
    } else if (operation == 5 && !same_image) {
        // A real exec canceled the old pending refs. A stale token must
        // fail even if the new image has already reused those numbers.
        bool denied = fixture->reservation.commit() == kErrBadFd;
        fixture->reservation.abort();
        retire = true;
        result = denied ? 1 : kErrIo;
    }
    {
        sync::ScopedLock guard(p->lock);
        if (p->fd_reservation_fixture != fixture || !fixture->busy) panic("proc: reservation fixture lifetime");
        if (retire) p->fd_reservation_fixture = nullptr;
        else fixture->busy = false;
    }
    if (retire) { fixture->~FdReservationFixture(); heap::free(fixture); }
    return result;
}

namespace sys {

// ---- file descriptors

vfs::File* take(uint64_t fd) {
    Process* p = fd_current();
    if (!p || fd >= kMaxFiles) return nullptr;
    sync::ScopedLock guard(p->lock);
    return vfs::try_dup(p->files[fd]);
}

bool take_many(const int32_t* fds, vfs::File** files, uint32_t count) {
    if ((!fds || !files) && count) return false;
    if (count > kMaxFiles) return false;
    Process* p = fd_current();
    uint32_t held = 0;
    if (p) {
        sync::ScopedLock guard(p->lock);
        for (; held < count; ++held) {
            int32_t fd = fds[held];
            if (fd < 0 || uint32_t(fd) >= kMaxFiles || !p->files[fd]) break;
            files[held] = vfs::try_dup(p->files[fd]);
            if (!files[held]) break;
        }
    }
    if (held == count) return true;
    for (uint32_t i = 0; i < held; ++i) vfs::close(files[i]);
    for (uint32_t i = 0; i < count; ++i) files[i] = nullptr;
    return false;
}

int64_t install(vfs::File* f, uint32_t from, uint8_t flags,
                Process::LinuxSocket socket, FdRef* capture) {
    if (!f) return kErrBadFd;
    Process* p = fd_current();
    int64_t e = kErrNoSyscall;
    if (p && (!capture || !capture->file)) {
        sync::ScopedLock guard(p->lock);
        e = kErrTooManyFiles;
        for (uint32_t i = from; i < kMaxFiles; ++i) {
            if (!slot_free(p, i)) continue;
            if (!slot_can_publish(p)) { e = kErrLimit; break; }
            vfs::File* held = capture ? vfs::try_dup(f) : nullptr;
            if (capture && !held) { e = kErrLimit; break; }
            publish_slot(p, i, f, flags, socket);
            if (capture) record_ref_locked(p, i, held, *capture);
            return i;
        }
    }
    vfs::close(f);
    return e;
}


int64_t duplicate(uint64_t from_fd, uint32_t min_fd, uint8_t flags) {
    Process* p = fd_current();
    if (!p || from_fd >= kMaxFiles) return kErrBadFd;
    sync::ScopedLock guard(p->lock);
    if (!p->files[from_fd]) return kErrBadFd;
    for (uint32_t i = min_fd; i < kMaxFiles; ++i) {
        if (!slot_free(p, i)) continue;
        if (!slot_can_publish(p)) return kErrLimit;
        vfs::File* f = vfs::try_dup(p->files[from_fd]);
        if (!f) return kErrLimit;
        publish_slot(p, i, f, flags, p->sockets[from_fd]);
        return i;
    }
    return kErrTooManyFiles;
}

int64_t duplicate_to(uint64_t from_fd, uint64_t target, uint8_t flags) {
    Process* p = fd_current();
    if (!p || from_fd >= kMaxFiles || target >= kMaxFiles) return kErrBadFd;
    vfs::File* old;
    {
        sync::ScopedLock guard(p->lock);
        if (!p->files[from_fd]) return kErrBadFd;
        if (from_fd == target) return int64_t(target);
        if (p->fd_pending[target]) return kErrBusy;
        if (!slot_can_publish(p)) return kErrLimit;
        vfs::File* f = vfs::try_dup(p->files[from_fd]);
        if (!f) return kErrLimit;
        old = p->files[target];
        publish_slot(p, uint32_t(target), f, flags, p->sockets[from_fd]);
    }
    vfs::close(old);
    return int64_t(target);
}

bool fd_snapshot(const FdRef& ref, uint8_t* flags, uint32_t* dir, Process::LinuxSocket* socket) {
    Process* p = fd_current();
    if (!p) return false;
    sync::ScopedLock guard(p->lock);
    if (!ref_matches_locked(p, ref)) return false;
    if (flags) *flags = p->fd_flags[ref.fd];
    if (dir) *dir = p->dir_index[ref.fd];
    if (socket) *socket = p->sockets[ref.fd];
    return true;
}

bool fd_update_flags(const FdRef& ref, uint8_t mask, uint8_t value) {
    Process* p = fd_current();
    if (!p) return false;
    sync::ScopedLock guard(p->lock);
    if (!ref_matches_locked(p, ref)) return false;
    p->fd_flags[ref.fd] = uint8_t((p->fd_flags[ref.fd] & ~mask) | (value & mask));
    return true;
}

bool fd_advance_dir(const FdRef& ref, uint32_t expected) {
    Process* p = fd_current();
    if (!p || expected == UINT32_MAX) return false;
    sync::ScopedLock guard(p->lock);
    if (!ref_matches_locked(p, ref) || p->dir_index[ref.fd] != expected) return false;
    ++p->dir_index[ref.fd];
    return true;
}

bool fd_update_socket(const FdRef& ref, const Process::LinuxSocket& socket) {
    Process* p = fd_current();
    if (!p) return false;
    sync::ScopedLock guard(p->lock);
    if (!ref_matches_locked(p, ref)) return false;
    p->sockets[ref.fd] = socket;
    return true;
}

constexpr uint64_t kChunk = 16 * 1024;  // bounce buffer between user memory and the VFS

int64_t read_held_file(vfs::File* f, uint64_t buffer, uint64_t length) {
    if (!f) return kErrBadFd;
    auto* dst = reinterpret_cast<uint8_t*>(buffer);
    if (length > (1u << 20)) length = 1u << 20;
    int64_t r = 0;
    if (length && !check_write(dst, length)) r = kErrBadAddress;
    uint8_t* bounce = nullptr;
    if (r == 0 && length) {
        bounce = static_cast<uint8_t*>(heap::alloc(length < kChunk ? length : kChunk));
        if (!bounce) r = kErrNoMemory;
    }
    // Files fill the whole buffer chunk by chunk; a device answers once (the console: one line).
    vfs::Stat st;
    bool regular = vfs::fstat(f, st) == 0 && st.type == vfs::Type::File;
    uint64_t done = 0;
    while (r == 0 && done < length) {
        uint64_t n = length - done < kChunk ? length - done : kChunk;
        int64_t got = vfs::read(f, bounce, n);
        if (got < 0) {
            if (done == 0) r = got;
            break;
        }
        if (got && !copy_to_user(dst + done, bounce, uint64_t(got))) {
            if (done == 0) r = kErrBadAddress;
            break;
        }
        done += uint64_t(got);
        if (!regular || uint64_t(got) < n || sched::killed()) break;
    }
    heap::free(bounce);
    return r < 0 ? r : int64_t(done);
}

int64_t sys_read(uint64_t fd, uint64_t buffer, uint64_t length) {
    FdRef ref;
    return fd_acquire(fd, ref) ? read_held_file(ref.file, buffer, length) : kErrBadFd;
}

int64_t write_held_file(vfs::File* f, uint64_t buffer, uint64_t length) {
    if (!f) return kErrBadFd;
    auto* src = reinterpret_cast<const uint8_t*>(buffer);
    if (length > (16u << 20)) length = 16u << 20;
    int64_t r = 0;
    if (length && !check_read(src, length)) r = kErrBadAddress;
    uint8_t* bounce = nullptr;
    if (r == 0 && length) {
        bounce = static_cast<uint8_t*>(heap::alloc(length < kChunk ? length : kChunk));
        if (!bounce) r = kErrNoMemory;
    }
    uint64_t done = 0;
    while (r == 0 && done < length) {
        uint64_t n = length - done < kChunk ? length - done : kChunk;
        if (!copy_from_user(bounce, src + done, n)) {
            if (done == 0) r = kErrBadAddress;
            break;
        }
        int64_t put = vfs::write(f, bounce, n);
        if (put < 0) {
            if (done == 0) r = put;
            break;
        }
        done += uint64_t(put);
        if (uint64_t(put) < n) break;
    }
    heap::free(bounce);
    return r < 0 ? r : int64_t(done);
}

int64_t sys_write(uint64_t fd, uint64_t buffer, uint64_t length) {
    FdRef ref;
    return fd_acquire(fd, ref) ? write_held_file(ref.file, buffer, length) : kErrBadFd;
}

// A path argument: copied into `out` (vfs::kMaxPath bytes).
int64_t user_path(uint64_t address, char* out) {
    int64_t n = copy_string(reinterpret_cast<const void*>(address), out, vfs::kMaxPath);
    if (n == kErrBadArgument) return kErrNameTooLong;
    return n < 0 ? n : 0;
}

int64_t sys_open(uint64_t path, uint64_t flags) {
    char p[vfs::kMaxPath];
    if (int64_t e = user_path(path, p)) return e;
    vfs::File* f;
    int64_t e = vfs::open(p, uint32_t(flags), f);
    if (e < 0) return e;
    return install(f, 0);
}

int64_t sys_close(uint64_t fd) {
    Process* p = fd_current();
    if (!p || fd >= kMaxFiles) return kErrBadFd;
    vfs::File* f;
    {
        sync::ScopedLock guard(p->lock);
        f = clear_slot(p, uint32_t(fd));
    }
    if (!f) return kErrBadFd;
    vfs::close(f);
    return 0;
}

int64_t sys_seek(uint64_t fd, uint64_t offset, uint64_t whence) {
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    int64_t r = vfs::seek(f, int64_t(offset), int32_t(whence));
    vfs::close(f);
    return r;
}

int64_t sys_stat(uint64_t path, uint64_t out) {
    char p[vfs::kMaxPath];
    if (int64_t e = user_path(path, p)) return e;
    vfs::Stat st;
    int64_t e = vfs::stat(p, st);
    if (e < 0) return e;
    return copy_to_user(reinterpret_cast<void*>(out), &st, sizeof(st)) ? 0 : kErrBadAddress;
}

int64_t sys_fstat(uint64_t fd, uint64_t out) {
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    vfs::Stat st;
    int64_t e = vfs::fstat(f, st);
    vfs::close(f);
    if (e < 0) return e;
    return copy_to_user(reinterpret_cast<void*>(out), &st, sizeof(st)) ? 0 : kErrBadAddress;
}

int64_t sys_readdir(uint64_t fd, uint64_t index, uint64_t out) {
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    vfs::DirEntry entry;
    int64_t r = index > 0xFFFFFFFFu ? 0 : vfs::readdir(f, uint32_t(index), entry);
    vfs::close(f);
    if (r == 1 && !copy_to_user(reinterpret_cast<void*>(out), &entry, sizeof(entry))) return kErrBadAddress;
    return r;
}

int64_t sys_path_op(uint64_t path, int64_t (*op)(const char*)) {
    char p[vfs::kMaxPath];
    if (int64_t e = user_path(path, p)) return e;
    return op(p);
}

int64_t sys_rename(uint64_t from, uint64_t to) {
    char a[vfs::kMaxPath], b[vfs::kMaxPath];
    if (int64_t e = user_path(from, a)) return e;
    if (int64_t e = user_path(to, b)) return e;
    return vfs::rename(a, b);
}

int64_t sys_dup(uint64_t fd) { return duplicate(fd, 0, 0); }

int64_t sys_dup2(uint64_t fd, uint64_t target) { return duplicate_to(fd, target, 0); }

int64_t sys_getcwd(uint64_t buffer, uint64_t capacity) {
    char path[vfs::kMaxPath];
    int64_t n = vfs::getcwd(path, sizeof(path));
    if (n < 0) return n;
    if (uint64_t(n) + 1 > capacity) return kErrNameTooLong;
    return copy_to_user(reinterpret_cast<void*>(buffer), path, uint64_t(n) + 1) ? n : kErrBadAddress;
}

int64_t sys_truncate(uint64_t fd, uint64_t size) {
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    int64_t r = vfs::truncate(f, size);
    vfs::close(f);
    return r;
}

int64_t sys_pipe(uint64_t out, uint8_t flags) {
    if (!check_write(reinterpret_cast<void*>(out), 8)) return kErrBadAddress;
    vfs::File *r, *w;
    if (int64_t e = vfs::pipe(r, w)) return e;
    FdReservation reservation;
    vfs::File* files[] = {r, w};
    int64_t e = reservation.reserve(files, 2, flags);
    if (e < 0) return e;
    int32_t fds[2] = {reservation.fd(0), reservation.fd(1)};
    if (!copy_to_user(reinterpret_cast<void*>(out), fds, sizeof(fds))) return kErrBadAddress;
    return reservation.commit();
}

// ---- memory given back, permissions

bool in_alloc_area(Process* p, uint64_t address, uint64_t length) {
    return (address & (kPage - 1)) == 0 && length > 0 && address >= kUserAllocBase && address + length > address &&
           address + length <= p->alloc_next;
}

int64_t unmap_mapping(Process* p, uint64_t address, uint64_t length);

int64_t sys_unmap(uint64_t address, uint64_t length) {
    Process* p = current();
    if (address >= kUserMapBase && address < kUserMapLimit) return unmap_mapping(p, address, length);
    length = mem::align_up(length, kPage);
    {
        sync::ScopedLock guard(p->lock);
        if (!in_alloc_area(p, address, length)) return kErrBadArgument;
    }
    // Frames of the program's own pages go back to the kernel; shared ones belong to their object.
    auto give_back = [](uint64_t frame, void* ctx) {
        if (frame & 1) return;
        pmm::free_page(pmm::phys_to_virt(frame));
        auto* proc = static_cast<Process*>(ctx);
        sync::ScopedLock guard(proc->lock);
        --proc->user_pages;
    };
    vmm::space_unmap_range(p->pml4, address, length / kPage, give_back, p);
    sync::ScopedLock guard(p->lock);
    // Merge with a neighbouring hole, or remember it (when the table is full the range is simply not reused).
    for (uint32_t i = 0; i < p->hole_count; ++i) {
        auto& h = p->holes[i];
        if (h.start + h.size == address) {
            h.size += length;
            return 0;
        }
        if (address + length == h.start) {
            h.start = address;
            h.size += length;
            return 0;
        }
    }
    if (p->hole_count < 32) p->holes[p->hole_count++] = {address, length};
    return 0;
}

int64_t sys_protect(uint64_t address, uint64_t length, uint64_t flags) {
    Process* p = current();
    if ((address & (kPage - 1)) || length == 0 || address + length < address || address + length > kUserEnd) return kErrBadArgument;
    vmm::PageFlags f = vmm::PageFlags::None;
    if (flags & 1) f = f | vmm::PageFlags::Write;
    if (flags & 2) f = f | vmm::PageFlags::Execute;
    populate(p, address, length);  // reserved pages nobody touched yet exist from now on
    for (uint64_t v = address; v < address + mem::align_up(length, kPage); v += kPage)
        if (!vmm::space_protect(p->pml4, v, f)) return kErrBadAddress;
    return 0;
}

// ---- futex: sleep while a user word holds an expected value

struct FutexWaiter {
    Process* process;
    uint64_t address;
    sync::Semaphore wake;
    FutexWaiter* next;
};

sync::SpinLock g_futex_lock;
FutexWaiter* g_futex_waiters = nullptr;

void futex_unlink(FutexWaiter* w) {
    for (FutexWaiter** pp = &g_futex_waiters; *pp; pp = &(*pp)->next) {
        if (*pp == w) {
            *pp = w->next;
            return;
        }
    }
}

int64_t sys_futex_wait(uint64_t address, uint64_t expected, uint64_t timeout_ms) {
    if (address & 3) return kErrBadArgument;
    FutexWaiter w{current(), address, {}, nullptr};
    {
        sync::ScopedLock guard(g_futex_lock);  // a wake cannot slip in between the check and the queueing
        uint32_t value;
        if (!copy_from_user(&value, reinterpret_cast<void*>(address), 4)) return kErrBadAddress;
        if (value != uint32_t(expected)) return kErrBusy;
        w.next = g_futex_waiters;
        g_futex_waiters = &w;
    }
    bool interrupted = false;
    if (timeout_ms == 0) {
        interrupted = !w.wake.wait_interruptible();
    } else {
        interrupted = w.wake.wait_for(timeout_ms) < 0;
    }
    sync::ScopedLock guard(g_futex_lock);
    futex_unlink(&w);  // still queued after a timeout or a kill
    return interrupted ? kErrInterrupted : 0;
}

int64_t sys_futex_wake(uint64_t address, uint64_t count) {
    Process* p = current();
    int64_t woken = 0;
    sync::ScopedLock guard(g_futex_lock);
    for (FutexWaiter** pp = &g_futex_waiters; *pp && uint64_t(woken) < count;) {
        FutexWaiter* w = *pp;
        if (w->process == p && w->address == address) {
            *pp = w->next;
            w->wake.signal();
            ++woken;
        } else {
            pp = &w->next;
        }
    }
    return woken;
}

int64_t mkdir_op(const char* p) { return vfs::mkdir(p); }

// ---- mmap: objects (shared memory, framebuffers) in the mapping area

// Caller holds the mapping transaction and the actual File mapping ref.
// Native checked TLB acknowledgement in space_unmap_range must complete
// before releasing the owner. A missing/foreign-type invariant violation
// cannot be treated as a successful release of backing.
void clear_shared_pages(Process* p, uint64_t address, uint64_t pages) {
    if (!pages) return;
    auto check_foreign = [](uint64_t frame, void*) {
        if (!(frame & 1)) panic("proc: non-Shared page in device mapping transaction");
    };
    if (vmm::space_unmap_range(p->pml4, address, pages, check_foreign, nullptr) != pages)
        panic("proc: incomplete Shared mapping teardown");
}

int64_t unmap_mapping(Process* p, uint64_t address, uint64_t length) {
    if (!p || p != mapping_current()) return kErrBadArgument;
    vfs::File* file = nullptr;
    {
        sync::MutexGuard transaction(p->mapping_lock);
        uint32_t slot;
        uint64_t size;
        {
            sync::ScopedLock guard(p->lock);
            for (slot = 0; slot < p->map_count; ++slot) if (p->maps[slot].start == address) break;
            if (slot == p->map_count) return kErrBadArgument; // whole mapping, by start
            file = p->maps[slot].file;
            size = p->maps[slot].size;
            // Native Device.Unmap(address) passes 0 for the whole mapping.
            // A supplied byte length must cover exactly the original
            // rounded extent; partial Shared unmap is not implemented.
            if (length && (length > kUserMapLimit - kUserMapBase || mem::align_up(length, kPage) != size))
                return kErrBadArgument;
        }
        if (!vfs::mapping_active(file) || !size || (size & (kPage - 1)))
            panic("proc: Shared mapping lost its backing owner");
        // Keep both committed map record and its File lease until PTEs
        // no longer exist on any CPU. Fork/new map cannot interleave.
        clear_shared_pages(p, address, size / kPage);
        {
            sync::ScopedLock guard(p->lock);
            if (slot >= p->map_count || p->maps[slot].start != address || p->maps[slot].file != file)
                panic("proc: mapping record changed inside transaction");
            for (uint32_t j = slot + 1; j < p->map_count; ++j) p->maps[j-1] = p->maps[j];
            p->maps[--p->map_count] = {};
        }
    }
    vfs::release_mapping(file); // callbacks outside both mapping and proc locks
    return 0;
}

int64_t map_held_file(vfs::File* source, uint64_t length, uint64_t flags) {
    Process* p = mapping_current();
    if (!p || length == 0 || length > kUserMapLimit - kUserMapBase || (flags & ~1ull)) return kErrBadArgument;
    if (!source) return kErrBadFd;
    const bool write = flags & 1;
    // Native x86 Shared mappings are readable; never turn a write-only FD
    // into read access or a read-only FD into a writable PTE.
    const uint32_t required = vfs::kRead | (write ? vfs::kWrite : 0);
    if ((vfs::flags(source) & required) != required) return kErrAccess;
    const uint64_t size = mem::align_up(length, kPage);
    vfs::File* file = nullptr;
    int64_t result = vfs::prepare_mapping(source, length, required, file);
    if (result < 0) return result;
    {
        sync::MutexGuard transaction(p->mapping_lock);
        uint32_t slot = 0;
        uint64_t at = 0;
        {
            // Reserve the gap by serialization (not a partially published
            // map record); the source's held owner spans all device calls.
            sync::ScopedLock guard(p->lock);
            uint64_t cursor = kUserMapBase, previous_end = kUserMapBase;
            for (; slot < p->map_count; ++slot) {
                const auto& m = p->maps[slot];
                if (m.start < previous_end || m.start >= kUserMapLimit || !m.size ||
                    (m.start & (kPage - 1)) || (m.size & (kPage - 1)) ||
                    m.size > kUserMapLimit - m.start) panic("proc: invalid Shared map order");
                // The following committed mapping also needs its guard page
                // when reusing an interior gap; don't underflow on adjacency.
                if (m.start >= cursor && size + kPage <= m.start - cursor) break;
                previous_end = m.start + m.size;
                cursor = previous_end + kPage;
            }
            if (p->map_count == kMaxMappings) result = kErrLimit;
            else if (cursor >= kUserMapLimit || size > kUserMapLimit - cursor) result = kErrNoMemory;
            else at = cursor;
        }
        if (!result) {
            uint64_t mapped = 0;
            for (uint64_t off = 0; off < size; off += kPage) {
                uint64_t phys = 0;
                bool wc = false;
                const int64_t e = vfs::map(file, off, phys, wc); // no proc spin lock held
                if (e != 0) { result = e < 0 ? e : kErrIo; break; }
                vmm::PageFlags pf = vmm::PageFlags::Shared | (write ? vmm::PageFlags::Write : vmm::PageFlags::None) |
                                    (wc ? vmm::PageFlags::WriteCombining : vmm::PageFlags::None);
                if (!vmm::space_map(p->pml4, at + off, phys, pf)) { result = kErrNoMemory; break; }
                ++mapped;
            }
            if (result < 0) {
                clear_shared_pages(p, at, mapped); // actual installed prefix, never clear somebody else's PTE
            } else {
                sync::ScopedLock guard(p->lock);
                if (mapped != size / kPage || p->map_count == kMaxMappings || slot > p->map_count)
                    panic("proc: incomplete Shared map publication");
                for (uint32_t j = p->map_count; j > slot; --j) p->maps[j] = p->maps[j - 1];
                p->maps[slot] = {at, size, file};
                ++p->map_count;
                file = nullptr; // transfer the dedicated mapping lease+File to the committed record
                result = int64_t(at);
            }
        }
    }
    if (file) vfs::release_mapping(file); // all partial PTEs already cleared and acknowledged
    return result;
}

int64_t sys_mmap(uint64_t fd, uint64_t length, uint64_t flags) {
    if (!length || length > kUserMapLimit - kUserMapBase || (flags & ~1ull)) return kErrBadArgument;
    FdRef source;
    return fd_acquire(fd, source) ? map_held_file(source.file, length, flags) : kErrBadFd;
}

// ---- poll, ioctl

int64_t sys_poll(uint64_t user_fds, uint64_t count, uint64_t timeout_ms) {
    if (count > kMaxPollFds) return kErrBadArgument;
    PollFd fds[kMaxPollFds];
    vfs::File* files[kMaxPollFds];
    uint32_t wanted[kMaxPollFds], ready[kMaxPollFds];
    if (count && !copy_from_user(fds, reinterpret_cast<void*>(user_fds), count * sizeof(PollFd))) return kErrBadAddress;
    for (uint32_t i = 0; i < count; ++i) {
        files[i] = fds[i].fd < 0 ? nullptr : take(uint64_t(fds[i].fd));
        wanted[i] = fds[i].events & (vfs::kPollIn | vfs::kPollOut);
    }
    int64_t r = vfs::poll_wait(files, wanted, ready, uint32_t(count), timeout_ms);
    for (uint32_t i = 0; i < count; ++i) {
        fds[i].revents = uint16_t(ready[i]);
        if (!files[i] && fds[i].fd >= 0) {
            fds[i].revents = 0x8000;  // a bad fd is "ready" with an error, like POLLNVAL
            if (r >= 0) ++r;
        }
        vfs::close(files[i]);
    }
    if (r >= 0 && count && !copy_to_user(reinterpret_cast<void*>(user_fds), fds, count * sizeof(PollFd))) return kErrBadAddress;
    return r;
}

int64_t sys_ioctl(uint64_t fd, uint64_t request, uint64_t arg) {
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    int64_t r = vfs::control(f, request, arg);
    vfs::close(f);
    return r;
}

// ---- shared memory and channels (neko/ipc.hpp)

int64_t install_new(int64_t e, vfs::File* f) { return e < 0 ? e : install(f, 0); }

int64_t sys_shm_create(uint64_t bytes) {
    vfs::File* f;
    int64_t e = ipc::shm_create(bytes, f);
    return install_new(e, f);
}

int64_t sys_ipc_name(uint64_t name, bool listen) {
    char n[ipc::kMaxName + 2];
    int64_t e = copy_string(reinterpret_cast<const void*>(name), n, sizeof(n));
    if (e < 0) return e == kErrBadArgument ? kErrNameTooLong : e;
    vfs::File* f;
    e = listen ? ipc::listen(n, f) : ipc::connect(n, f);
    return install_new(e, f);
}

int64_t sys_ipc_accept(uint64_t fd) {
    vfs::File* l = take(fd);
    if (!l) return kErrBadFd;
    vfs::File* f;
    int64_t e = ipc::accept(l, f);
    vfs::close(l);
    return install_new(e, f);
}

int64_t sys_ipc_send(uint64_t fd, uint64_t data, uint64_t length, uint64_t attach_fd) {
    if (length > ipc::kMaxMessage) return kErrBadArgument;
    uint8_t buffer[ipc::kMaxMessage];
    if (length && !copy_from_user(buffer, reinterpret_cast<void*>(data), length)) return kErrBadAddress;
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    vfs::File* attach = nullptr;
    if (int64_t(attach_fd) >= 0 && !(attach = take(attach_fd))) {
        vfs::close(f);
        return kErrBadFd;
    }
    int64_t r = ipc::send(f, buffer, length, attach);
    vfs::close(attach);  // the message holds its own reference
    vfs::close(f);
    return r;
}

int64_t sys_ipc_recv(uint64_t fd, uint64_t out, uint64_t capacity, uint64_t fd_out) {
    if (capacity > ipc::kMaxMessage) capacity = ipc::kMaxMessage;
    if (capacity && !check_write(reinterpret_cast<void*>(out), capacity)) return kErrBadAddress;
    if (fd_out && !check_write(reinterpret_cast<void*>(fd_out), sizeof(int32_t))) return kErrBadAddress;
    vfs::File* f = take(fd);
    if (!f) return kErrBadFd;
    uint8_t buffer[ipc::kMaxMessage];
    vfs::File* attached = nullptr;
    int64_t r = ipc::recv(f, buffer, capacity, attached);
    vfs::close(f);
    if (r > 0 && !copy_to_user(reinterpret_cast<void*>(out), buffer, uint64_t(r))) r = kErrBadAddress;
    int32_t new_fd = -1;
    FdReservation received;
    if (attached) {
        if (r < 0 || !fd_out) vfs::close(attached); // no result requested or valid; never reserve
        else {
            int64_t e = received.reserve(&attached, 1);
            if (e < 0) return e;
            new_fd = received.fd(0);
        }
    }
    if (fd_out && !copy_to_user(reinterpret_cast<void*>(fd_out), &new_fd, sizeof(new_fd))) r = kErrBadAddress;
    if (r >= 0) {
        int64_t e = received.commit();
        if (e < 0) return e;
    }
    return r;
}

}  // namespace sys
using namespace sys;

int64_t install_file(vfs::File* f) {
    if (!f) return kErrNoMemory;
    if (!current()) {
        vfs::close(f);
        return kErrNoSyscall;
    }
    return install(f, 0);
}

int64_t install_socket_file(vfs::File* f, uint8_t kind, uint32_t ip, uint16_t port, bool connected) {
    if (!f) return kErrNoMemory;
    // An IRQ interrupted in a synchronous socket call must not inspect or
    // consume that thread's stack-owned request.
    if (!fd_current()) { vfs::close(f); return kErrNoSyscall; }
    sched::Thread* t = sched::current();
    SocketInstallRequest* req = t ? t->socket_install : nullptr;
    if (!req) return install_file(f);
    if (req->used || !req->installed || req->installed->file ||
        (kind != 3 && kind != 4) || !vfs::socket_context(f)) {
        vfs::close(f);
        return kErrBadArgument;
    }
    req->used = true;
    Process::LinuxSocket socket{kind, uint8_t(connected), port, ip};
    if (!req->replace)
        return sys::install(f, 0, req->flags, socket, req->installed);

    Process* p = fd_current();
    int64_t result = kErrBadFd;
    vfs::File* old = nullptr;
    if (p) {
        sync::ScopedLock guard(p->lock);
        if (ref_matches_locked(p, *req->replace)) {
            result = kErrLimit;
            if (slot_can_publish(p)) {
                vfs::File* held = vfs::try_dup(f);
                if (held) {
                    uint32_t fd = req->replace->fd;
                    old = p->files[fd];
                    publish_slot(p, fd, f, p->fd_flags[fd], socket);
                    record_ref_locked(p, fd, held, *req->installed);
                    result = fd;
                }
            }
        }
    }
    // Replacement is atomic; the old File and any failed incoming File
    // are closed outside the slot lock, with their real native callbacks.
    vfs::close(old);
    if (result < 0) vfs::close(f);
    return result;
}

vfs::File* acquire_socket_file(int64_t fd, void** context) {
    if (!context) return nullptr;
    *context = nullptr;
    if (fd < 0 || !fd_current()) return nullptr;
    sched::Thread* t = sched::current();
    SocketInstallRequest* req = t ? t->socket_install : nullptr;
    vfs::File* held = nullptr;
    if (req && req->input) {
        if (uint64_t(fd) != req->input->fd || !fd_matches_current(*req->input)) return nullptr;
        held = vfs::try_dup(req->input->file);
    } else held = take(uint64_t(fd));
    void* socket = vfs::socket_context(held);
    if (!socket) {
        vfs::close(held);
        return nullptr;
    }
    *context = socket;
    return held;
}

void* socket_of(int64_t fd) {
    // Legacy non-owning introspection only. Native socket operations now
    // use acquire_socket_file and retain the actual File through I/O.
    void* context;
    vfs::File* held = acquire_socket_file(fd, &context);
    vfs::close(held);
    return context;
}

namespace sys {
int64_t remove_op(const char* p) { return vfs::remove(p); }
int64_t chdir_op(const char* p) { return vfs::chdir(p); }

int64_t sys_spawn(uint64_t name, uint64_t args) {
    char n[vfs::kMaxPath], a[512];
    if (copy_string(reinterpret_cast<const void*>(name), n, sizeof(n)) < 0) return kErrBadAddress;
    if (args && copy_string(reinterpret_cast<const void*>(args), a, sizeof(a)) < 0) return kErrBadAddress;
    return spawn(n, args ? a : nullptr);
}

int64_t sys_alloc(uint64_t bytes) {
    Process* p = current();
    if (bytes == 0 || bytes > kUserAllocLimit - kUserAllocBase) return kErrBadArgument;
    uint64_t size = mem::align_up(bytes, kPage);
    uint64_t at = 0;
    {
        sync::ScopedLock guard(p->lock);  // threads of one process allocate concurrently
        for (uint32_t i = 0; i < p->hole_count && !at; ++i) {  // a range given back with unmap, first fit
            if (p->holes[i].size < size) continue;
            at = p->holes[i].start;
            p->holes[i].start += size;
            p->holes[i].size -= size;
            if (p->holes[i].size == 0) p->holes[i] = p->holes[--p->hole_count];
        }
        if (!at) {
            if (p->alloc_next + size > kUserAllocLimit) return kErrNoMemory;
            at = p->alloc_next;
            p->alloc_next += size;
        }
    }
    // Only reserved: every page appears zeroed on its first touch (demand_page); unmap gives them back.
    return int64_t(at);
}

int64_t sys_process_info(uint64_t index, uint64_t out) {
    ProcessInfo i;
    if (!info(uint32_t(index), i)) return 0;
    return copy_to_user(reinterpret_cast<void*>(out), &i, sizeof(i)) ? 1 : kErrBadAddress;
}

int64_t sys_thread_create(uint64_t rip, uint64_t stack_top, uint64_t arg) {
    Process* p = current();
    if (rip >= kUserEnd || stack_top >= kUserEnd || (stack_top & 15) != 0) return kErrBadArgument;
    {
        sync::ScopedLock guard(g_lock);
        if (p->exiting) return kErrInterrupted;
        if (p->threads >= kMaxThreads) return kErrLimit;
        ++p->threads;
    }
    StartInfo start{p, rip, stack_top, arg, 0};
    uint32_t tid = start_thread(p, start);
    if (!tid) {
        sync::ScopedLock guard(g_lock);
        --p->threads;
        return kErrNoMemory;
    }
    return tid;
}

}  // namespace sys

}  // namespace neko::proc

// Returns 1 when the frame must go back with iretq (every register restored: sigreturn, a signal handler
// started), 0 for the fast sysret (which loses rcx and r11, as the syscall instruction allows).
extern "C" uint64_t neko_syscall_dispatch(neko::proc::SyscallFrame* f) {
    using namespace neko;
    using namespace neko::proc;
    int64_t r = kErrNoSyscall;
    if (f->rax == uint64_t(Syscall::SigReturn) && !(current() && current()->linux_abi)) {
        sys_sigreturn(f);
        check_killed();
        deliver(f);   // another signal may be waiting
        return 1;
    }
    if (f->rip >= kUserEnd) exit_current(kErrBadAddress);  // sysret to a non-canonical rip would fault in ring 0
    if (Process* p = current(); p && p->linux_abi) {
        // Nekotia's own calls at 0x4E00 + n (a Linux program talking the window protocol, ports/netsurf/nekotia.c).
        if (f->rax >= 0x4E00 && f->rax < 0x4E00 + 128) f->rax -= 0x4E00;
        else return linux::dispatch(f);
    }
    switch (Syscall(f->rax)) {
        case Syscall::Exit: exit_current(int64_t(f->rdi));
        case Syscall::Write:
            r = sys_write(f->rdi, f->rsi, f->rdx);
            if (r == kErrBrokenPipe) signal(current()->pid, kSigPipe);  // default: exit 141; a handler may catch it
            break;
        case Syscall::Read: r = sys_read(f->rdi, f->rsi, f->rdx); break;
        case Syscall::GetPid: r = current()->pid; break;
        case Syscall::Yield: sched::yield(); r = 0; break;
        case Syscall::Sleep: sched::sleep_ms(f->rdi); r = 0; break;
        case Syscall::Uptime: r = int64_t(time::uptime_ms()); break;
        case Syscall::Spawn: r = sys_spawn(f->rdi, f->rsi); break;
        case Syscall::Wait: r = f->rdi > 0xFFFFFFFFu ? kErrNotFound : wait(uint32_t(f->rdi)); break;
        case Syscall::Alloc: r = sys_alloc(f->rdi); break;
        case Syscall::ProcessInfo: r = sys_process_info(f->rdi, f->rsi); break;
        case Syscall::Kill: r = f->rdi > 0xFFFFFFFFu ? kErrNotFound : kill(uint32_t(f->rdi)); break;
        case Syscall::ThreadCreate: r = sys_thread_create(f->rdi, f->rsi, f->rdx); break;
        case Syscall::ThreadExit: sched::exit();
        case Syscall::ThreadId: r = sched::current_id(); break;
        case Syscall::Open: r = sys_open(f->rdi, f->rsi); break;
        case Syscall::Close: r = sys_close(f->rdi); break;
        case Syscall::Seek: r = sys_seek(f->rdi, f->rsi, f->rdx); break;
        case Syscall::Stat: r = sys_stat(f->rdi, f->rsi); break;
        case Syscall::FStat: r = sys_fstat(f->rdi, f->rsi); break;
        case Syscall::ReadDir: r = sys_readdir(f->rdi, f->rsi, f->rdx); break;
        case Syscall::MakeDir: r = sys_path_op(f->rdi, mkdir_op); break;
        case Syscall::Remove: r = sys_path_op(f->rdi, remove_op); break;
        case Syscall::Dup: r = sys_dup(f->rdi); break;
        case Syscall::Dup2: r = sys_dup2(f->rdi, f->rsi); break;
        case Syscall::ChangeDir: r = sys_path_op(f->rdi, chdir_op); break;
        case Syscall::GetCwd: r = sys_getcwd(f->rdi, f->rsi); break;
        case Syscall::Rename: r = sys_rename(f->rdi, f->rsi); break;
        case Syscall::Truncate: r = sys_truncate(f->rdi, f->rsi); break;
        case Syscall::Pipe: r = sys_pipe(f->rdi); break;
        case Syscall::FutexWait: r = sys_futex_wait(f->rdi, f->rsi, f->rdx); break;
        case Syscall::FutexWake: r = sys_futex_wake(f->rdi, f->rsi); break;
        case Syscall::Unmap: r = sys_unmap(f->rdi, f->rsi); break;
        case Syscall::Protect: r = sys_protect(f->rdi, f->rsi, f->rdx); break;
        case Syscall::Poll: r = sys_poll(f->rdi, f->rsi, f->rdx); break;
        case Syscall::Mmap: r = sys_mmap(f->rdi, f->rsi, f->rdx); break;
        case Syscall::Ioctl: r = sys_ioctl(f->rdi, f->rsi, f->rdx); break;
        case Syscall::ShmCreate: r = sys_shm_create(f->rdi); break;
        case Syscall::IpcListen: r = sys_ipc_name(f->rdi, true); break;
        case Syscall::IpcConnect: r = sys_ipc_name(f->rdi, false); break;
        case Syscall::IpcAccept: r = sys_ipc_accept(f->rdi); break;
        case Syscall::IpcSend: r = sys_ipc_send(f->rdi, f->rsi, f->rdx, f->r10); break;
        case Syscall::IpcRecv: r = sys_ipc_recv(f->rdi, f->rsi, f->rdx, f->r10); break;
        case Syscall::SigAction: r = sys_sigaction(f->rdi, f->rsi, f->rdx); break;
        case Syscall::SigSend: r = f->rdi > 0xFFFFFFFFu ? kErrNotFound : signal(uint32_t(f->rdi), uint32_t(f->rsi)); break;
        case Syscall::SetTls:
            if (f->rdi >= kUserEnd) {
                r = kErrBadAddress;
                break;
            }
            sched::current()->fs_base = f->rdi;
#if !NEKO_HOSTED
            __asm__ volatile("wrmsr" : : "c"(0xC0000100u), "a"(uint32_t(f->rdi)), "d"(uint32_t(f->rdi >> 32)));
#endif
            r = 0;
            break;
        default:
            if (f->rax < kMaxSyscalls && g_syscalls[f->rax]) r = g_syscalls[f->rax](f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9);
            break;
    }
    f->rax = uint64_t(r);
    check_killed();
    return deliver(f) ? 1 : 0;
}

template bool neko::proc::sig::deliver<neko::proc::SyscallFrame>(neko::proc::SyscallFrame* f);
