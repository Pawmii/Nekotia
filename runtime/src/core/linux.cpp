// Linux compatibility layer (neko/linux.hpp): the x86_64 Linux system calls a static musl/glibc program
// makes, translated onto Nekotia. Errors become -errno; structures are converted at the boundary.
//
//   files      open/openat, read/write (+ readv/writev, pread/pwrite), stat family, getdents64, fcntl,
//              dup/dup2/dup3, pipe/pipe2, poll/ppoll/select/pselect6, ioctl (a terminal on /dev/console,
//              device requests passed through), mkdir/unlink/rename/rmdir, getcwd/chdir, readlink of
//              /proc/self/exe, /dev/urandom, /dev/tty
//   memory     brk (a demand-paged heap above the image), mmap (anonymous, files copied in, devices
//              mapped), munmap, mprotect, madvise
//   threads    clone (threads: CLONE_VM | CLONE_THREAD, with SETTLS / CHILD_CLEARTID / PARENT_SETTID),
//              futex (wait/wake, bitset variants, requeue as a wake), set_tid_address, arch_prctl, exit
//   sockets    AF_INET TCP and UDP on the kernel's C# stack: socket/connect/bind/listen/accept4,
//              sendto/recvfrom/sendmsg/recvmsg (one buffer), shutdown, get/setsockopt, getsockname/peername
//   time       clock_gettime/getres (REALTIME from the RTC, MONOTONIC from the timer), gettimeofday, time,
//              nanosleep, clock_nanosleep
//   process    getpid/gettid/getppid, uid/gid calls (root), uname, exit_group, wait4, kill/tkill/tgkill,
//              rt_sigaction/rt_sigprocmask (recorded; handlers are not called yet: default actions and
//              SIG_IGN work), sysinfo, getrlimit/prlimit64, getrandom, sched_getaffinity
//
// Not there (yet): fork/vfork/execve, AF_UNIX and IPv6 sockets, epoll, signal handlers, dynamic linking.
#include <neko/linux.hpp>
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include <neko/ipc.hpp>

#include "linux_internal.hpp"
#include "process_internal.hpp"

namespace neko::linux {
namespace {

using namespace proc;
using proc::sys::take;

// ---------------------------------------------------------------- errors

constexpr int64_t EPERM = 1, ENOENT = 2, EINTR = 4, EIO = 5, ENOEXEC = 8, EBADF = 9, ECHILD = 10, EAGAIN = 11,
                  ENOMEM = 12, EACCES = 13, EFAULT = 14, EBUSY = 16, EEXIST = 17, ENOTDIR = 20, EISDIR = 21,
                  EINVAL = 22, EMFILE = 24, ENOTTY = 25, ESPIPE = 29, EPIPE = 32, ERANGE = 34, ENAMETOOLONG = 36,
                  ENOSYS = 38, E2BIG = 7, ENOTEMPTY = 39, ENOTSOCK = 88, EPROTONOSUPPORT = 93, EOPNOTSUPP = 95,
                  EAFNOSUPPORT = 97, ENOTCONN = 107, ETIMEDOUT = 110, ECONNREFUSED = 111, EINPROGRESS = 115;

int64_t errno_of(int64_t e) {
    switch (e) {
        case kErrBadArgument: return -EINVAL;
        case kErrNotFound: return -ENOENT;
        case kErrNoMemory: return -ENOMEM;
        case kErrBadAddress: return -EFAULT;
        case kErrNoSyscall: return -ENOSYS;
        case kErrBadExecutable: return -ENOEXEC;
        case kErrNotChild: return -ECHILD;
        case kErrInterrupted: return -EINTR;
        case kErrLimit: return -EAGAIN;
        case kErrExists: return -EEXIST;
        case kErrNotDirectory: return -ENOTDIR;
        case kErrIsDirectory: return -EISDIR;
        case kErrNotEmpty: return -ENOTEMPTY;
        case kErrBadFd: return -EBADF;
        case kErrTooManyFiles: return -EMFILE;
        case kErrNameTooLong: return -ENAMETOOLONG;
        case kErrBusy: return -EBUSY;
        case kErrAccess: return -EBADF;
        case kErrNotSupported: return -EOPNOTSUPP;
        case kErrIo: return -EIO;
        case kErrBrokenPipe: return -EPIPE;
    }
    return e < 0 ? -EIO : e;
}

int64_t ret(int64_t r) { return r < 0 ? errno_of(r) : r; }

template <typename T>
bool get(uint64_t user, T& out) { return copy_from_user(&out, reinterpret_cast<const void*>(user), sizeof(T)); }
template <typename T>
bool put(uint64_t user, const T& in) { return copy_to_user(reinterpret_cast<void*>(user), &in, sizeof(T)); }

Process* self() { return proc::current(); }

// ---------------------------------------------------------------- random

struct Rng {
    uint32_t key[8];
    uint64_t counter;
    bool seeded;
    sync::SpinLock lock;
};
Rng g_rng;

uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

void chacha_block(const uint32_t key[8], uint64_t counter, uint32_t out[16]) {
    uint32_t s[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, key[0], key[1], key[2], key[3],
                      key[4], key[5], key[6], key[7], uint32_t(counter), uint32_t(counter >> 32), 0x4e656b6f, 0x74696121};
    uint32_t x[16];
    mem::copy(x, s, sizeof(x));
    auto quarter = [&](int a, int b, int c, int d) {
        x[a] += x[b], x[d] = rotl(x[d] ^ x[a], 16);
        x[c] += x[d], x[b] = rotl(x[b] ^ x[c], 12);
        x[a] += x[b], x[d] = rotl(x[d] ^ x[a], 8);
        x[c] += x[d], x[b] = rotl(x[b] ^ x[c], 7);
    };
    for (int i = 0; i < 10; ++i) {
        quarter(0, 4, 8, 12), quarter(1, 5, 9, 13), quarter(2, 6, 10, 14), quarter(3, 7, 11, 15);
        quarter(0, 5, 10, 15), quarter(1, 6, 11, 12), quarter(2, 7, 8, 13), quarter(3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) out[i] = x[i] + s[i];
}

bool hardware_random(uint64_t& v) {
#if NEKO_HOSTED
    (void)v;
    return false;
#else
    static int has = -1;
    if (has < 0) {
        uint32_t a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        has = (c >> 30) & 1;
    }
    if (!has) return false;
    for (int i = 0; i < 10; ++i) {
        uint8_t ok;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
        if (ok) return true;
    }
    return false;
#endif
}

// Mixes 256 bits of whatever entropy there is into the key: RDRAND, or the jitter of timing loops.
void stir() {
    for (int i = 0; i < 8; i += 2) {
        uint64_t v = 0;
        if (!hardware_random(v)) {
            for (int k = 0; k < 64; ++k) {
                uint64_t t0 = cpu::read_tsc();
                for (volatile int spin = 0; spin < (int(t0 & 7) + 1) * 13; spin = spin + 1) {
                }
                v = (v << 5 | v >> 59) ^ (cpu::read_tsc() - t0) ^ t0;
            }
        }
        g_rng.key[i] ^= uint32_t(v);
        g_rng.key[i + 1] ^= uint32_t(v >> 32);
    }
    g_rng.key[0] ^= uint32_t(time::uptime_ms());
    g_rng.seeded = true;
}

// ---------------------------------------------------------------- time

uint64_t g_realtime_base_ms = 0;  // RTC at boot, in ms since 1970 (local time, as QEMU gives it)

}  // namespace

uint64_t realtime_ms() {
    if (!g_realtime_base_ms && proc::detail::g_syscalls[49]) {
        int64_t now = proc::detail::g_syscalls[49](0, 0, 0, 0, 0, 0);  // drivers/platform/Rtc.neko: seconds since 1970
        if (now > 0) g_realtime_base_ms = uint64_t(now) * 1000 - time::uptime_ms();
    }
    return g_realtime_base_ms + time::uptime_ms();
}

namespace {

struct Timespec {
    int64_t sec, nsec;
};

Timespec clock_now(uint64_t clock) {
    uint64_t ms = (clock == 0 || clock == 5 || clock == 8 || clock == 11) ? realtime_ms() : time::uptime_ms();
    uint64_t sub_ms = 0;
    uint64_t mhz = sysinfo::cpu_mhz();
    if (mhz) sub_ms = (cpu::read_tsc() / mhz) % 1000;  // µs within the ms: smoother than the 1 ms tick
    return {int64_t(ms / 1000), int64_t((ms % 1000) * 1000000 + sub_ms * 1000)};
}

uint64_t ms_of(const Timespec& t) { return uint64_t(t.sec) * 1000 + uint64_t(t.nsec + 999999) / 1000000; }

// ---------------------------------------------------------------- files

constexpr uint8_t kNonBlock = sys::kFdNonBlock, kCloexec = sys::kFdCloexec;

bool nonblocking(uint64_t fd) {
    FdRef ref;
    uint8_t flags = 0;
    return fd_acquire(fd, ref) && sys::fd_snapshot(ref, &flags, nullptr, nullptr) && (flags & kNonBlock);
}

// The file at fd is not ready for `what` and the fd is non-blocking.
bool would_block(uint64_t fd, uint32_t what) {
    if (!nonblocking(fd)) return false;
    vfs::File* f = take(fd);
    if (!f) return false;
    uint32_t r = vfs::poll(f, what);
    vfs::close(f);
    return !(r & (what | vfs::kPollHup));
}

uint32_t open_flags(uint64_t linux_flags) {
    uint32_t access = linux_flags & 3;
    uint32_t f = access == 0 ? vfs::kRead : access == 1 ? vfs::kWrite : vfs::kRead | vfs::kWrite;
    if (linux_flags & 0x40) f |= vfs::kCreate;
    if (linux_flags & 0x80) f |= vfs::kExclusive;
    if (linux_flags & 0x200) f |= vfs::kTruncate;
    if (linux_flags & 0x400) f |= vfs::kAppend;
    return f;
}

// /dev/urandom and /dev/random.
int64_t random_read(void*, uint64_t, void* buffer, uint64_t length) {
    random_bytes(buffer, length);
    return int64_t(length);
}
int64_t random_write(void*, uint64_t, const void*, uint64_t length) { return int64_t(length); }
const vfs::DeviceOps kRandomOps = {random_read, random_write, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

// A path for the VFS: dirfd must be AT_FDCWD (-100) for relative paths; a few Linux names are mapped.
int64_t path_at(int64_t dirfd, uint64_t user, char* out) {
    if (int64_t e = sys::user_path(user, out)) return e;
    if (out[0] != '/' && dirfd != -100 && out[0]) return kErrNotSupported;
    if (str::equals(out, "/dev/tty") || str::equals(out, "/dev/stdout") || str::equals(out, "/dev/stderr"))
        str::copy(out, "/dev/console", vfs::kMaxPath);
    if (!out[0]) return kErrNotFound;
    return 0;
}

#if defined(NEKO_VKPROBE_VM_TRACE)
// Isolated guest-loader image only: never built into the release kernel. No kernel addresses
// or user buffer contents; the marker and name select this single first-party fixture.
bool trace_vkloader() {
    vfs::Stat st;
    return self() && str::equals(self()->name, "vkprobe") && vfs::stat("/etc/vkprobe-loader-test", st) == 0;
}
#endif

int64_t do_open(int64_t dirfd, uint64_t path, uint64_t flags) {
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(dirfd, path, p)) return ret(e);
    vfs::File* f = nullptr;
    int64_t e;
    if (str::equals(p, "/dev/urandom") || str::equals(p, "/dev/random")) {
        f = vfs::open_object("urandom", &kRandomOps, nullptr, vfs::kRead | vfs::kWrite);
        e = f ? 0 : kErrNoMemory;
    } else {
        e = vfs::open(p, open_flags(flags), f);
    }
    if (e < 0) return ret(e);
    if (flags & 0x10000) {  // O_DIRECTORY
        vfs::Stat st;
        if (vfs::fstat(f, st) < 0 || st.type != vfs::Type::Directory) {
            vfs::close(f);
            return -ENOTDIR;
        }
    }
    int64_t fd = sys::install(f, 0, sys::linux_fd_flags(uint32_t(flags)));
    if (fd < 0) return ret(fd);
#if defined(NEKO_VKPROBE_VM_TRACE)
    if (trace_vkloader()) {
        serial::write("[vkvm] open "); serial::write(p);
        serial::write(" fd="); serial::write_dec(fd); serial::write("\n");
    }
#endif
    return fd;
}

struct LinuxStat {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks;
    int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t reserved[3];
};
static_assert(sizeof(LinuxStat) == 144, "struct stat on x86_64");

uint32_t g_console_id = ~0u;

bool is_console(vfs::File* f) {
    if (g_console_id == ~0u) {
        vfs::Stat c;
        if (vfs::stat("/dev/console", c) == 0) g_console_id = c.id;
    }
    vfs::Stat st;
    return vfs::fstat(f, st) == 0 && st.id == g_console_id;
}

LinuxStat convert(const vfs::Stat& s, bool socket, uint64_t shm_size = 0) {
    LinuxStat out{};
    out.dev = 1;
    out.ino = s.id ? s.id : 1;
    out.nlink = s.type == vfs::Type::Directory ? 2 : 1;
    switch (s.type) {
        case vfs::Type::Directory: out.mode = 0040755; break;
        case vfs::Type::Device: out.mode = socket ? 0140777 : 0020666; break;
        default: out.mode = 0100755;  // everything may be a program: there are no permission bits
    }
    out.size = s.type == vfs::Type::File ? int64_t(s.size) : 0;
    // Only a typed, fixed-size native shared-memory object has a nonzero
    // Device size in Linux stat; ordinary character devices remain size zero.
    if (s.type == vfs::Type::Device && !socket) out.size = int64_t(shm_size);
    out.blksize = 4096;
    out.blocks = (out.size + 511) / 512;
    uint64_t base = realtime_ms() - time::uptime_ms();
    out.mtime = int64_t((base + s.modified_ms) / 1000);
    out.ctime = int64_t((base + s.created_ms) / 1000);
    out.atime = out.mtime;
    return out;
}

int64_t do_stat_path(int64_t dirfd, uint64_t path, uint64_t out, uint64_t flags) {
    if (flags & 0x1000) {  // AT_EMPTY_PATH: the fd itself
        char c;
        if (!copy_from_user(&c, reinterpret_cast<void*>(path), 1) || c == 0) {
            vfs::File* f = take(uint64_t(dirfd));
            if (!f) return -EBADF;
            vfs::Stat st;
            int64_t e = vfs::fstat(f, st);
            bool socket = vfs::socket_context(f) != nullptr;
            uint64_t shm_size = 0;
            ipc::shared_memory_size_of(f, shm_size);
            vfs::close(f);
            if (e < 0) return ret(e);
            return put(out, convert(st, socket, shm_size)) ? 0 : -EFAULT;
        }
    }
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(dirfd, path, p)) return ret(e);
    vfs::Stat st;
    if (str::equals(p, "/dev/urandom") || str::equals(p, "/dev/random")) {
        st = {};
        st.type = vfs::Type::Device;
    } else if (int64_t e = vfs::stat(p, st)) {
        return ret(e);
    }
    return put(out, convert(st, false)) ? 0 : -EFAULT;
}

int64_t do_fstat(uint64_t fd, uint64_t out) {
    vfs::File* f = take(fd);
    if (!f) return -EBADF;
    vfs::Stat st;
    int64_t e = vfs::fstat(f, st);
    bool socket = vfs::socket_context(f) != nullptr || unix::is_unix(fd);
    uint64_t memfd_size;
    bool memfd = events::memfd_size_of(f, memfd_size);
    uint64_t shm_size = 0;
    ipc::shared_memory_size_of(f, shm_size);
    vfs::close(f);
    if (memfd) {  // a regular file to the program
        st = {};
        st.type = vfs::Type::File;
        st.size = memfd_size;
        return put(out, convert(st, false)) ? 0 : -EFAULT;
    }
    if (e < 0) {  // anonymous objects (urandom, shared memory): a character device
        st = {};
        st.type = vfs::Type::Device;
    }
    return put(out, convert(st, socket, shm_size)) ? 0 : -EFAULT;
}

int64_t do_getdents64(uint64_t fd, uint64_t buffer, uint64_t length) {
    FdRef ref;
    if (!fd_acquire(fd, ref)) return -EBADF;
    uint8_t out[1024];
    uint64_t used = 0, total = 0;
    int64_t result = 0;
    for (;;) {
        vfs::DirEntry e;
        uint32_t index;
        if (!sys::fd_snapshot(ref, nullptr, &index, nullptr)) { result = -EBADF; break; }
        int64_t r = vfs::readdir(ref.file, index, e);
        if (r < 0) {
            result = ret(r);
            break;
        }
        if (r == 0) break;
        uint64_t name = str::length(reinterpret_cast<const char*>(e.name));
        uint64_t reclen = mem::align_up(19 + name + 1, 8);
        if (total + used + reclen > length) {
            if (total + used == 0) result = -EINVAL;
            break;
        }
        if (used + reclen > sizeof(out)) {  // flush
            if (!copy_to_user(reinterpret_cast<uint8_t*>(buffer) + total, out, used)) {
                result = -EFAULT;
                break;
            }
            total += used;
            used = 0;
        }
        uint8_t* d = out + used;
        mem::set(d, 0, reclen);
        uint64_t ino = uint64_t(index) + 2, off = uint64_t(index) + 1;
        uint16_t rl = uint16_t(reclen);
        mem::copy(d, &ino, 8);
        mem::copy(d + 8, &off, 8);
        mem::copy(d + 16, &rl, 2);
        d[18] = e.type == vfs::Type::Directory ? 4 : e.type == vfs::Type::Device ? 2 : 8;
        mem::copy(d + 19, e.name, name);
        if (!sys::fd_advance_dir(ref, index)) { result = -EBADF; break; }
        used += reclen;
    }
    if (result < 0) return result;
    if (used && !copy_to_user(reinterpret_cast<uint8_t*>(buffer) + total, out, used)) return -EFAULT;
    return int64_t(total + used);
}

int64_t unix_simple(uint64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, bool sending);

int64_t do_read(uint64_t fd, uint64_t buffer, uint64_t length) {
    FdRef ref;
    uint8_t flags;
    if (!fd_acquire(fd, ref) || !sys::fd_snapshot(ref, &flags, nullptr, nullptr)) return -EBADF;
    const bool nonblock = flags & kNonBlock;
    int64_t r;
    // Check/read the exact counter under its own native lock, with the
    // flags observed for this actual slot. Poll-before-relookup could lose
    // a readiness race or block on a different open File.
    if (events::counter_read(ref.file, nonblock, buffer, length, r)) return r == kErrBusy ? -EAGAIN : ret(r);
    if (nonblock && unix::is_unix(fd)) {
        if (!fd_matches_current(ref)) return -EBADF;
        return unix_simple(fd, buffer, length, 0, false); // existing Unix message path
    }
    if (nonblock && !(vfs::poll(ref.file, vfs::kPollIn) & (vfs::kPollIn | vfs::kPollHup))) return -EAGAIN;
    r = sys::read_held_file(ref.file, buffer, length);
    return r == kErrBusy ? -EAGAIN : ret(r);
}

int64_t do_write(uint64_t fd, uint64_t buffer, uint64_t length) {
    FdRef ref;
    uint8_t flags;
    if (!fd_acquire(fd, ref) || !sys::fd_snapshot(ref, &flags, nullptr, nullptr)) return -EBADF;
    const bool nonblock = flags & kNonBlock;
    int64_t r;
    if (events::counter_write(ref.file, nonblock, buffer, length, r)) return r == kErrBusy ? -EAGAIN : ret(r);
    if (nonblock && unix::is_unix(fd)) {
        if (!fd_matches_current(ref)) return -EBADF;
        return unix_simple(fd, buffer, length, 0, true); // existing Unix message path
    }
    if (nonblock && !(vfs::poll(ref.file, vfs::kPollOut) & (vfs::kPollOut | vfs::kPollHup))) return -EAGAIN;
    r = sys::write_held_file(ref.file, buffer, length);
    if (r == kErrBrokenPipe) signal(self()->pid, kSigPipe);  // ignored when the program said SIG_IGN
    return ret(r);
}

struct Iovec {
    uint64_t base, length;
};

int64_t do_iov(uint64_t fd, uint64_t iov, uint64_t count, bool writing) {
    if (count > 1024) return -EINVAL;
    int64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        Iovec v;
        if (!get(iov + i * sizeof(Iovec), v)) return total ? total : -EFAULT;
        if (!v.length) continue;
        int64_t r = writing ? do_write(fd, v.base, v.length) : do_read(fd, v.base, v.length);
        if (r < 0) return total ? total : r;
        total += r;
        if (uint64_t(r) < v.length) break;
    }
    return total;
}

int64_t do_pread(uint64_t fd, uint64_t buffer, uint64_t length, int64_t offset, bool writing) {
    vfs::File* f = take(fd);
    if (!f) return -EBADF;
    int64_t old = vfs::seek(f, 0, vfs::kSeekCurrent);
    vfs::close(f);
    if (old < 0) return -ESPIPE;
    if (offset < 0) return -EINVAL;
    int64_t pos = sys::sys_seek(fd, uint64_t(offset), vfs::kSeekSet);
    if (pos < 0) return ret(pos);
    int64_t r = writing ? do_write(fd, buffer, length) : do_read(fd, buffer, length);
    int64_t restored = sys::sys_seek(fd, uint64_t(old), vfs::kSeekSet);
    return r < 0 || restored >= 0 ? r : ret(restored);
}

// ---- terminal ioctls on /dev/console; device requests (display, audio) passed through.
// Linux takes an unsigned int command. musl may sign-extend _IOWR values into RSI.
int64_t do_ioctl(uint64_t fd, uint32_t request, uint64_t arg) {
    FdRef ref;
    if (!fd_acquire(fd, ref)) return -EBADF;
    vfs::File* f = ref.file;
    bool console = is_console(f);
    bool socket = vfs::socket_context(f) != nullptr;
    vfs::Stat st;
    bool device = vfs::fstat(f, st) == 0 && st.type == vfs::Type::Device;
    int64_t r = -ENOTTY;
    switch (request) {
        case 0x5401:  // TCGETS
            if (console) {
                uint8_t t[60] = {};
                uint32_t flags[4] = {0x500, 0x5, 0xBF, 0x8A3B};  // ICRNL|IXON, OPOST|ONLCR, CS8|CREAD|B38400, ISIG|ICANON|ECHO…
                mem::copy(t, flags, 16);
                const uint8_t cc[] = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22};
                mem::copy(t + 17, cc, sizeof(cc));
                r = copy_to_user(reinterpret_cast<void*>(arg), t, 36) ? 0 : -EFAULT;
            }
            break;
        case 0x5402: case 0x5403: case 0x5404:  // TCSETS, TCSETSW, TCSETSF: the console keeps its line mode
            if (console) r = 0;
            break;
        case 0x5413:  // TIOCGWINSZ
            if (console) {
                uint16_t w[4] = {uint16_t(console::rows()), uint16_t(console::columns()), 0, 0};
                if (!w[0]) w[0] = 25, w[1] = 80;
                r = copy_to_user(reinterpret_cast<void*>(arg), w, 8) ? 0 : -EFAULT;
            }
            break;
        case 0x540F:  // TIOCGPGRP
            if (console) r = put(arg, int32_t(self()->pid)) ? 0 : -EFAULT;
            break;
        case 0x5410:  // TIOCSPGRP
            if (console) r = 0;
            break;
        case 0x5421: {  // FIONBIO
            int32_t on = 0;
            if (!get(arg, on)) r = -EFAULT;
            else r = sys::fd_update_flags(ref, kNonBlock, on ? kNonBlock : 0) ? 0 : -EBADF;
            break;
        }
        case 0x541B:  // FIONREAD: "something" when readable
            r = put(arg, int32_t((vfs::poll(f, vfs::kPollIn) & vfs::kPollIn) ? 1 : 0)) ? 0 : -EFAULT;
            break;
        default:
            if (device && !console && !socket) r = ret(vfs::control(f, request, arg));
    }
    return r;
}

int64_t do_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg) {
    if (cmd == 0 || cmd == 1030) { // F_DUPFD / F_DUPFD_CLOEXEC
        if (arg >= kMaxFiles) {
            FdRef ref;
            return fd_acquire(fd, ref) ? -EINVAL : -EBADF;
        }
        return ret(sys::duplicate(fd, uint32_t(arg), cmd == 1030 ? kCloexec : 0));
    }
    FdRef ref;
    if (!fd_acquire(fd, ref)) return -EBADF;
    uint8_t flags = 0;
    if (!sys::fd_snapshot(ref, &flags, nullptr, nullptr)) return -EBADF;
    switch (cmd) {
        case 1: return (flags & kCloexec) ? 1 : 0; // F_GETFD
        case 2: return sys::fd_update_flags(ref, kCloexec, arg & 1 ? kCloexec : 0) ? 0 : -EBADF;
        case 3: { // F_GETFL
            uint32_t vflags = vfs::flags(ref.file);
            uint64_t access = (vflags & vfs::kRead) && (vflags & vfs::kWrite) ? 2 : (vflags & vfs::kWrite) ? 1 : 0;
            return int64_t(access | ((flags & kNonBlock) ? 0x800 : 0) | ((vflags & vfs::kAppend) ? 0x400 : 0));
        }
        case 4: return sys::fd_update_flags(ref, kNonBlock, arg & 0x800 ? kNonBlock : 0) ? 0 : -EBADF;
        case 5: case 6: case 7: return 0; // F_GETLK / F_SETLK / F_SETLKW
    }
    return -EINVAL;
}

// ---- poll and select

struct LinuxPollFd {
    int32_t fd;
    int16_t events, revents;
};
constexpr int16_t POLLIN = 1, POLLPRI = 2, POLLOUT = 4, POLLERR = 8, POLLHUP = 16, POLLNVAL = 32;

// Waits for `count` (fd, wanted) pairs; ready[i] gets Linux revents. Number ready, or -errno.
int64_t poll_fds(const int32_t* fds, const int16_t* events, int16_t* revents, uint32_t count, uint64_t timeout_ms) {
    // The caller's timeout is an overall budget, not the first observed
    // timer's expiry. Keep a finite request distinct from the no-deadline
    // sentinel and avoid overflowing the absolute monotonic deadline.
    constexpr uint64_t kWaitSliceMs = 60000;
    const bool infinite = timeout_ms == ~0ull;
    const uint64_t start = time::uptime_ms();
    const uint64_t until = timeout_ms > ~0ull - start ? ~0ull : start + timeout_ms;
    vfs::File* files[kMaxPollFds];
    uint32_t wanted[kMaxPollFds];
    uint32_t index[kMaxPollFds];
    uint32_t n = 0;
    int64_t invalid = 0;
    for (uint32_t i = 0; i < count; ++i) {
        revents[i] = 0;
        if (fds[i] < 0) continue;
        vfs::File* f = take(uint64_t(fds[i]));
        if (!f) {
            revents[i] = POLLNVAL;
            ++invalid;
            continue;
        }
        if (n == kMaxPollFds) {
            vfs::close(f);
            continue;
        }
        files[n] = f;
        // Ordinary readable data is not POLLPRI. There is no separate
        // priority-readiness provider in the native VFS interface.
        wanted[n] = ((events[i] & (POLLIN | 0x40)) ? vfs::kPollIn : 0) | ((events[i] & (POLLOUT | 0x100)) ? vfs::kPollOut : 0);
        index[n++] = i;
    }
    int64_t count_ready = invalid;
    if (n) {
        for (;;) {
            // A rearm/disarm can happen while either scan is in progress.
            // Observe first, then register the wait only if that revision
            // still matches. Every iteration uses the same held Files,
            // never a renewed lookup of the original numeric descriptors.
            const uint64_t observed = vfs::poll_revision();
            count_ready = invalid;
            for (uint32_t k = 0; k < n; ++k) {
                uint32_t ready = vfs::poll(files[k], wanted[k]);
                int16_t ev = 0;
                if (ready & vfs::kPollIn) ev |= int16_t(events[index[k]] & (POLLIN | 0x40));
                if (ready & vfs::kPollOut) ev |= int16_t(events[index[k]] & (POLLOUT | 0x100));
                if (ready & vfs::kPollHup) ev |= POLLHUP;
                revents[index[k]] = ev;
                if (ev) ++count_ready;
            }
            if (count_ready || !timeout_ms) break;
            if (sched::interrupt_pending(sched::current())) { count_ready = -EINTR; break; }
            const uint64_t cap_start = time::uptime_ms();
            if (!infinite && cap_start >= until) break;

            // An armed timer needs a real deadline wake because its
            // expiration itself does not issue vfs::notify(). Recompute
            // its cap on every scan, including timers inside epoll.
            // A timer not requested for reading must not shorten a wait.
            uint64_t cap = ~0ull;
            for (uint32_t k = 0; k < n; ++k) {
                if (wanted[k] & vfs::kPollIn) cap = events::poll_timeout_cap(files[k], cap);
            }
            uint64_t now = time::uptime_ms();
            if (!infinite && now >= until) continue; // one final readiness scan
            if (cap != ~0ull) {
                // Account conservatively for time spent obtaining the
                // caps. An early slice only rescans, never returns zero.
                uint64_t elapsed = now - cap_start;
                cap = elapsed < cap ? cap - elapsed : 0;
            }
            if (!infinite && until - now < cap) cap = until - now;
            if (!cap) continue; // timer due since the scan; check readiness
            if (cap != ~0ull && cap > kWaitSliceMs) cap = kWaitSliceMs;
            const int64_t changed = vfs::wait_poll_change(observed, cap);
            if (changed < 0) { count_ready = ret(changed); break; }
            // Notification or expiry/slice: rescan actual object state.
        }
    } else if (!invalid && timeout_ms) {  // nothing to wait for: just the time
        if (timeout_ms == ~0ull) return -EINTR;  // would never end; a signal is the only way out
        sched::sleep_ms(timeout_ms);
    }
    for (uint32_t k = 0; k < n; ++k) vfs::close(files[k]);
    return count_ready;
}

int64_t do_poll(uint64_t user, uint64_t count, uint64_t timeout_ms) {
    if (count > kMaxPollFds) return -EINVAL;
    LinuxPollFd p[kMaxPollFds];
    if (count && !copy_from_user(p, reinterpret_cast<void*>(user), count * sizeof(LinuxPollFd))) return -EFAULT;
    int32_t fds[kMaxPollFds];
    int16_t events[kMaxPollFds], revents[kMaxPollFds];
    for (uint64_t i = 0; i < count; ++i) fds[i] = p[i].fd, events[i] = p[i].events;
    int64_t r = poll_fds(fds, events, revents, uint32_t(count), timeout_ms);
    if (r < 0) return r;
    for (uint64_t i = 0; i < count; ++i) p[i].revents = revents[i];
    if (count && !copy_to_user(reinterpret_cast<void*>(user), p, count * sizeof(LinuxPollFd))) return -EFAULT;
    return r;
}

uint64_t timeout_of(uint64_t user_timespec) {  // ~0 = none
    if (!user_timespec) return ~0ull;
    Timespec t;
    if (!get(user_timespec, t)) return 0;
    return ms_of(t);
}

int64_t do_select(uint64_t nfds, uint64_t readfds, uint64_t writefds, uint64_t exceptfds, uint64_t timeout_ms) {
    if (nfds > kMaxFiles) nfds = kMaxFiles;
    uint64_t r = 0, w = 0, e = 0;
    if (readfds && !get(readfds, r)) return -EFAULT;
    if (writefds && !get(writefds, w)) return -EFAULT;
    if (exceptfds && !get(exceptfds, e)) return -EFAULT;
    int32_t fds[kMaxFiles];
    int16_t events[kMaxFiles], revents[kMaxFiles];
    uint32_t n = 0;
    for (uint32_t fd = 0; fd < nfds; ++fd) {
        int16_t ev = int16_t(((r >> fd) & 1 ? POLLIN : 0) | ((w >> fd) & 1 ? POLLOUT : 0));
        if (!ev) continue;
        fds[n] = int32_t(fd);
        events[n++] = ev;
    }
    int64_t got = poll_fds(fds, events, revents, n, timeout_ms);
    if (got < 0) return got;
    uint64_t ro = 0, wo = 0;
    int64_t bits = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (revents[i] & POLLNVAL) return -EBADF;
        if (revents[i] & (POLLIN | POLLHUP | POLLERR) && (events[i] & POLLIN)) ro |= 1ull << fds[i], ++bits;
        if (revents[i] & (POLLOUT | POLLERR) && (events[i] & POLLOUT)) wo |= 1ull << fds[i], ++bits;
    }
    uint64_t zero = 0;
    if (readfds && !put(readfds, ro)) return -EFAULT;
    if (writefds && !put(writefds, wo)) return -EFAULT;
    if (exceptfds && !put(exceptfds, zero)) return -EFAULT;
    return bits;
}

// ---------------------------------------------------------------- memory

int64_t do_brk(uint64_t want) {
    Process* p = self();
    if (want < p->brk_start || want > p->brk_start + kLinuxBrkMax || want >= kUserAllocBase) return int64_t(p->brk_end);
    uint64_t old_top = mem::align_up(p->brk_end, pmm::kPageSize), new_top = mem::align_up(want, pmm::kPageSize);
    if (new_top < old_top) {  // shrinking: the pages above go back (they were demand paged, maybe untouched)
        for (uint64_t v = new_top; v < old_top; v += pmm::kPageSize) {
            uint64_t phys = vmm::space_translate(p->pml4, v);
            if (phys == ~0ull) continue;
            vmm::space_unmap_range(p->pml4, v, 1, [](uint64_t frame, void* ctx) {
                if (frame & 1) return;
                pmm::free_page(pmm::phys_to_virt(frame));
                --static_cast<Process*>(ctx)->user_pages;
            }, p);
        }
    }
    sync::ScopedLock guard(p->lock);
    p->brk_end = want;
    return int64_t(want);
}

// The descriptor may be closed or rebound by another thread while mmap is filling pages.
struct MappingInput {
    vfs::File* file = nullptr;
    ~MappingInput() { if (file) vfs::close(file); }
};

int64_t copy_mapped_file(vfs::File* file, uint64_t at, uint64_t offset, uint64_t length) {
    constexpr uint64_t max_chunk = 16 * 1024;
    uint64_t chunk = length < max_chunk ? length : max_chunk;
    void* bounce = heap::alloc(chunk);
    if (!bounce) return -ENOMEM;
    int64_t error = 0;
    for (uint64_t done = 0; done < length;) {
        uint64_t request = length - done < chunk ? length - done : chunk;
        int64_t n = vfs::read_at(file, offset + done, bounce, request);
        if (n < 0) { error = ret(n); break; }
        if (n == 0) break; // true EOF; final partial page stays zero-filled
        if (uint64_t(n) > request) { error = -EIO; break; }
        void* dst = reinterpret_cast<void*>(at + done);
        if (!check_write(dst, uint64_t(n)) || !copy_to_user(dst, bounce, uint64_t(n))) {
            error = -EFAULT; break;
        }
        done += uint64_t(n); // a positive short read is progress, not EOF
    }
    heap::free(bounce);
    return error;
}

int64_t do_mmap(uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, int64_t fd, uint64_t offset) {
    if (length == 0 || (offset & (pmm::kPageSize - 1))) return -EINVAL;
    if (length > ~uint64_t(0) - (pmm::kPageSize - 1)) return -ENOMEM;
    uint64_t size = mem::align_up(length, pmm::kPageSize);
    bool anonymous = flags & 0x20, fixed = flags & 0x10;
    MappingInput input;
    if (!anonymous) {
        input.file = take(uint64_t(fd));
        if (!input.file) return -EBADF;
        vfs::Stat st{};
        int64_t status = vfs::fstat(input.file, st);
        if (status < 0) return ret(status);
        if (st.type == vfs::Type::Device) {
            // Native Device ABI supports only offset-zero readable Shared
            // mappings, optionally writable, no execute or PROT_NONE and
            // no private-copy/device MAP_FIXED semantics. Keep the exact
            // already-held File; a sibling may rebind the numeric FD.
            if (fixed || offset) return -EINVAL;
            if (flags != 1 || !(prot & 1) || (prot & ~3ull)) return -EOPNOTSUPP;
            uint32_t required = vfs::kRead | ((prot & 2) ? vfs::kWrite : 0);
            if ((vfs::flags(input.file) & required) != required) return -EACCES;
            return ret(sys::map_held_file(input.file, length, (prot & 2) ? 1 : 0));
        }
        if (st.type != vfs::Type::File || !(vfs::flags(input.file) & vfs::kRead)) return -EACCES;
        if (length > uint64_t(INT64_MAX) || offset > uint64_t(INT64_MAX) - length) return -EINVAL;
    }
    if (size > kUserAllocLimit - kUserAllocBase) return -ENOMEM;
    if (fixed) {
        // Only inside memory the program has reserved. Fill non-executable, apply final rights below.
        uint64_t end = self()->alloc_next;
        if (addr < kUserAllocBase || addr > end || size > end - addr || (addr & (pmm::kPageSize - 1))) return -ENOMEM;
        int64_t e = sys::sys_protect(addr, size, 1);
        if (e < 0) return ret(e);
        uint8_t zero[256] = {};
        for (uint64_t off = 0; off < size; off += sizeof(zero)) {
            if (!copy_to_user(reinterpret_cast<uint8_t*>(addr) + off, zero, sizeof(zero))) {
                sys::sys_protect(addr, size, 0); // incomplete image: do not leave it writable or executable
                return -EFAULT;
            }
        }
    }
    uint64_t at = addr;
    if (!fixed) {
        int64_t r = sys::sys_alloc(size);
        if (r < 0) return -ENOMEM;
        at = uint64_t(r);
    }
    // One retained file, explicit offsets: dup/close/read on the original fd cannot redirect the fill.
    int64_t error = input.file ? copy_mapped_file(input.file, at, offset, length) : 0;
    if (!error && (!(prot & 2) || (prot & 4) || fixed))
        error = ret(sys::sys_protect(at, size, (prot & 2 ? 1 : 0) | (prot & 4 ? 2 : 0)));
    if (error < 0) {
        if (fixed) sys::sys_protect(at, size, 0);
        else sys::sys_unmap(at, size);
        return error;
    }
    return int64_t(at);
}

int64_t do_munmap(uint64_t addr, uint64_t length) {
    if (addr >= kUserMapBase && addr < kUserMapLimit) {
        if (!length) return -EINVAL; // Linux has no native whole-map sentinel
        return ret(sys::unmap_mapping(self(), addr, length));
    }
    if (addr >= kUserAllocBase && addr < kUserAllocLimit) return ret(sys::sys_unmap(addr, length));
    return 0;  // the image, the stack, brk: nothing to give back this way
}

int64_t do_mprotect(uint64_t addr, uint64_t length, uint64_t prot) {
    if (prot == 0) return 0;  // PROT_NONE (guard pages): pages stay readable
    if (addr >= kUserEnd) return -ENOMEM;
    return ret(sys::sys_protect(addr, length, (prot & 2 ? 1 : 0) | (prot & 4 ? 2 : 0)));
}

// ---------------------------------------------------------------- sockets

constexpr uint8_t kTcpNew = 1, kUdpNew = 2, kTcp = 3, kUdp = 4;

int64_t pending_read(void*, uint64_t, void*, uint64_t) { return kErrNotSupported; }
int64_t pending_write(void*, uint64_t, const void*, uint64_t) { return kErrNotSupported; }
const vfs::DeviceOps kPendingSocketOps = {pending_read, pending_write, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

int64_t net_call(uint32_t number, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t e = 0) {
    SyscallHandler h = proc::detail::g_syscalls[number];
    return h ? h(a, b, c, d, e, 0) : kErrNoSyscall;
}

struct SocketView {
    FdRef ref;
    Process::LinuxSocket state{};
    explicit SocketView(uint64_t fd) {
        if (fd_acquire(fd, ref)) refresh();
    }
    bool refresh() {
        state = {};
        return sys::fd_snapshot(ref, nullptr, nullptr, &state) && state.kind;
    }
    explicit operator bool() const { return state.kind != 0; }
    Process::LinuxSocket* operator->() { return &state; }
};

// The Linux caller supplies flags or an exact held replacement identity;
// C# creates the actual File, then completes directly into this request.
// No temporary numeric fd or post-publication metadata write is needed.
int64_t net_install(uint32_t number, uint64_t a, uint64_t b, SocketView* replace,
                    const FdRef* input, uint8_t flags, FdRef& installed) {
    sched::Thread* t = sched::current();
    if (!t || t->socket_install) return kErrBusy;
    SocketInstallRequest request{replace ? &replace->ref : nullptr, input, &installed, flags, false};
    t->socket_install = &request;
    int64_t result = net_call(number, a, b);
    t->socket_install = nullptr;
    if (result < 0 || !request.used || !installed.file || uint64_t(result) != installed.fd) {
        if (installed.file) fd_close_exact(installed);
        return result < 0 ? result : kErrIo;
    }
    return result;
}

int64_t net_with_input(const SocketView& socket, uint32_t number, uint64_t a = 0,
                       uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
    sched::Thread* t = sched::current();
    if (!t || t->socket_install) return kErrBusy;
    SocketInstallRequest request{nullptr, &socket.ref, nullptr, 0, false};
    t->socket_install = &request;
    int64_t result = net_call(number, socket.ref.fd, a, b, c, d);
    t->socket_install = nullptr;
    return result;
}

int64_t replace_socket(SocketView& socket, uint32_t number, uint64_t a, uint64_t b = 0) {
    FdRef installed;
    int64_t made = net_install(number, a, b, &socket, nullptr, 0, installed);
    if (made < 0) return made;
    socket.ref.take_from(installed);
    return socket.refresh() ? 0 : kErrBadFd;
}

bool read_address(uint64_t user, uint64_t length, uint32_t& ip, uint16_t& port) {
    uint8_t a[16];
    if (length < 8 || !copy_from_user(a, reinterpret_cast<void*>(user), 8)) return false;
    if (a[0] != 2 || a[1] != 0) return false;  // AF_INET
    port = uint16_t(a[2] << 8 | a[3]);
    ip = uint32_t(a[4]) << 24 | uint32_t(a[5]) << 16 | uint32_t(a[6]) << 8 | a[7];
    return true;
}

int64_t write_address(uint64_t user, uint64_t length_ptr, uint32_t ip, uint16_t port) {
    if (!user || !length_ptr) return 0;
    uint32_t capacity;
    if (!get(length_ptr, capacity)) return -EFAULT;
    uint8_t a[16] = {2, 0, uint8_t(port >> 8), uint8_t(port), uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8), uint8_t(ip)};
    if (!copy_to_user(reinterpret_cast<void*>(user), a, capacity < 16 ? capacity : 16)) return -EFAULT;
    uint32_t sixteen = 16;
    return put(length_ptr, sixteen) ? 0 : -EFAULT;
}

int64_t do_socket(uint64_t domain, uint64_t type, uint64_t protocol) {
    if (domain == 1) {  // AF_UNIX: stream, datagram, seqpacket
        uint64_t kind = type & 0xF;
        if (kind != 1 && kind != 2 && kind != 5) return -EPROTONOSUPPORT;
        return ret(unix::create(int(kind), uint32_t(type)));
    }
    if (domain != 2) return -EAFNOSUPPORT;
    uint64_t kind = type & 0xF;
    if (kind != 1 && kind != 2) return -EPROTONOSUPPORT;
    vfs::File* f = vfs::open_object("socket", &kPendingSocketOps, nullptr, vfs::kRead | vfs::kWrite);
    if (!f) return -ENOMEM;
    Process::LinuxSocket socket{};
    socket.kind = kind == 1 ? kTcpNew : kUdpNew;
    return ret(sys::install(f, 0, sys::linux_fd_flags(uint32_t(type)), socket));
}

// A UDP socket that has a real C# socket behind it (bound to `port`, 0 = any).
int64_t ensure_udp(SocketView& s, uint16_t port) {
    if (!s) return -ENOTSOCK;
    if (s->kind == kUdp) return 0;
    if (s->kind != kUdpNew) return -EINVAL;
    return ret(replace_socket(s, 43, port));
}

// ---- AF_UNIX (linux_unix.cpp): the name in a sockaddr_un, messages with SCM_RIGHTS

bool unix_name(uint64_t addr, uint64_t length, char* name, uint32_t& n) {
    if (length < 3 || length > 2 + unix::kMaxName) return false;
    uint8_t a[2 + unix::kMaxName];
    if (!copy_from_user(a, reinterpret_cast<void*>(addr), length)) return false;
    if (a[0] != 1 || a[1] != 0) return false;  // AF_UNIX
    n = uint32_t(length - 2);
    mem::copy(name, a + 2, n);
    if (name[0]) {  // a path: up to its NUL
        uint32_t k = 0;
        while (k < n && name[k]) ++k;
        n = k;
    }
    return n > 0;
}

int64_t unix_address_out(uint64_t addr, uint64_t length_ptr, const char* name, uint32_t n) {
    if (!addr) return 0;
    if (!length_ptr) return -EFAULT;
    uint32_t capacity;
    if (!get(length_ptr, capacity)) return -EFAULT;
    uint8_t a[2 + unix::kMaxName + 1] = {1, 0};
    mem::copy(a + 2, name, n);
    uint32_t total = 2 + n + (n && name[0] ? 1 : 0);
    if (!copy_to_user(reinterpret_cast<void*>(addr), a, capacity < total ? capacity : total)) return -EFAULT;
    return put(length_ptr, total) ? 0 : -EFAULT;
}

struct CmsgHeader {
    uint64_t length;
    int32_t level, type;
};

// sendmsg/recvmsg on an AF_UNIX socket: one bounded snapshot of each
// user input, real File refs, and one unpublished receiver reservation.
// The native subset reports control omission with MSG_CTRUNC, including
// MSG_PEEK (which never grants a descriptor and does not consume the queue).
int64_t unix_message(uint64_t fd, uint64_t msg, uint64_t flags, bool sending) {
    struct Header {
        uint64_t name;
        uint32_t name_length, pad0;
        uint64_t iov, iov_count, control, control_length;
        int32_t flags, pad1;
    } m{};
    static_assert(sizeof(Header) == 56 && sizeof(CmsgHeader) == 16);
    if (!get(msg, m)) return -EFAULT;
    if (m.iov_count > 1024) return -EINVAL;
    constexpr uint64_t kMax = 128 * 1024;
    constexpr uint64_t kMaxSendControl = 1024; // <=32 separate aligned SCM_RIGHTS headers
    constexpr uint64_t kMaxRecvControl = sizeof(CmsgHeader) + unix::kMaxFilesPerMessage * sizeof(int32_t);
    constexpr int32_t kMsgCTrunc = 8;
    struct Storage {
        Iovec* iov = nullptr;
        uint8_t* data = nullptr;
        ~Storage() { heap::free(iov); heap::free(data); }
    } storage;
    if (m.iov_count) {
        const uint64_t bytes = m.iov_count * sizeof(Iovec);
        storage.iov = static_cast<Iovec*>(heap::alloc(bytes));
        if (!storage.iov) return -ENOMEM;
        if (!copy_from_user(storage.iov, reinterpret_cast<const void*>(m.iov), bytes)) return -EFAULT;
    }
    uint64_t total = 0;
    for (uint64_t i = 0; i < m.iov_count; ++i) {
        if (storage.iov[i].length > uint64_t(INT64_MAX) - total) return -EINVAL;
        total += storage.iov[i].length;
    }
    if (total > kMax) total = kMax;
    storage.data = static_cast<uint8_t*>(heap::alloc(total ? total : 1));
    if (!storage.data) return -ENOMEM;
    const bool block = !nonblocking(fd) && !(flags & 0x40); // MSG_DONTWAIT
    if (sending) {
        uint64_t at = 0;
        for (uint64_t i = 0; i < m.iov_count && at < total; ++i) {
            const Iovec& v = storage.iov[i];
            uint64_t n = v.length < total - at ? v.length : total - at;
            if (n && !copy_from_user(storage.data + at, reinterpret_cast<const void*>(v.base), n)) return -EFAULT;
            at += n;
        }
        int32_t fds[unix::kMaxFilesPerMessage]{};
        uint32_t nfds = 0;
        if (m.control_length) {
            if (!m.control) return -EFAULT;
            if (m.control_length < sizeof(CmsgHeader) || m.control_length > kMaxSendControl) return -EINVAL;
            uint8_t control[kMaxSendControl];
            if (!copy_from_user(control, reinterpret_cast<const void*>(m.control), m.control_length)) return -EFAULT;
            for (uint64_t off = 0; off < m.control_length;) {
                uint64_t remain = m.control_length - off;
                if (remain < sizeof(CmsgHeader)) return -EINVAL;
                CmsgHeader h{};
                mem::copy(&h, control + off, sizeof(h));
                if (h.length < sizeof(h) || h.length > remain) return -EINVAL;
                if (h.level != 1 || h.type != 1) return -EOPNOTSUPP; // only SOL_SOCKET/SCM_RIGHTS
                uint64_t payload = h.length - sizeof(h);
                if (!payload || (payload % sizeof(int32_t)) ||
                    payload / sizeof(int32_t) > unix::kMaxFilesPerMessage - nfds) return -EINVAL;
                mem::copy(fds + nfds, control + off + sizeof(h), payload);
                nfds += uint32_t(payload / sizeof(int32_t));
                // The last header may use CMSG_LEN rather than CMSG_SPACE;
                // any short final alignment padding is not another header.
                uint64_t step = (h.length + 7) & ~7ull;
                off += step < remain ? step : remain;
            }
        }
        if (nfds && !total) return -EINVAL; // no orphaned rights-only queue record
        int64_t r = unix::send_message(fd, storage.data, total, fds, nfds, block);
        if (r == kErrBrokenPipe && !(flags & 0x4000)) signal(self()->pid, kSigPipe);
        return r == kErrBusy ? -EAGAIN : ret(r);
    }

    uint32_t capacity = 0;
    if (m.control && m.control_length >= sizeof(CmsgHeader) + sizeof(int32_t)) {
        uint64_t slots = (m.control_length - sizeof(CmsgHeader)) / sizeof(int32_t);
        capacity = slots > unix::kMaxFilesPerMessage ? unix::kMaxFilesPerMessage : uint32_t(slots);
        // Header/name outputs happen after control bytes; don't permit them
        // to overlap and overwrite a successfully returned descriptor number.
        uint64_t control_bytes = (sizeof(CmsgHeader) + uint64_t(capacity) * 4 + 7) & ~7ull;
        if (control_bytes > m.control_length) control_bytes = m.control_length;
        auto valid_range = [](uint64_t a, uint64_t n) { return a < kUserEnd && n <= kUserEnd - a; };
        const uint64_t name_bytes = m.name_length < 2 ? m.name_length : 2;
        if (!valid_range(m.control, control_bytes) || !valid_range(msg, sizeof(Header)) ||
            (m.name && !valid_range(m.name, name_bytes))) return -EFAULT;
        auto disjoint = [](uint64_t a, uint64_t n, uint64_t b, uint64_t len) {
            return !n || !len || a + n <= b || b + len <= a;
        };
        if (!disjoint(m.control, control_bytes, msg, sizeof(Header)) ||
            (m.name && !disjoint(m.control, control_bytes, m.name, name_bytes))) return -EINVAL;
    }
    FdReservation received;
    bool control_truncated = false;
    uint32_t fd_flags = (flags & 0x40000000) ? 0x80000 : 0; // MSG_CMSG_CLOEXEC
    int64_t r = unix::receive_message(fd, storage.data, total, &received, capacity, fd_flags,
                                      block, flags & 2, control_truncated);
    if (r < 0) return r == kErrBusy ? -EAGAIN : ret(r);
    if (uint64_t(r) > total) return -EIO;
    uint64_t at = 0;
    for (uint64_t i = 0; i < m.iov_count && at < uint64_t(r); ++i) {
        const Iovec& v = storage.iov[i];
        uint64_t n = v.length < uint64_t(r) - at ? v.length : uint64_t(r) - at;
        if (n && !copy_to_user(reinterpret_cast<void*>(v.base), storage.data + at, n)) return -EFAULT;
        at += n;
    }
    uint64_t control_used = 0;
    const uint32_t nfds = received.size();
    if (nfds) {
        // Copy only initialized bytes including any reported alignment pad.
        // CMSG_LEN without full padding is legal and never overreported.
        alignas(8) uint8_t control[kMaxRecvControl + 7]{};
        CmsgHeader h{sizeof(CmsgHeader) + uint64_t(nfds) * sizeof(int32_t), 1, 1};
        mem::copy(control, &h, sizeof(h));
        for (uint32_t i = 0; i < nfds; ++i) {
            int32_t value = received.fd(i);
            mem::copy(control + sizeof(h) + i * sizeof(value), &value, sizeof(value));
        }
        control_used = (h.length + 7) & ~7ull;
        if (control_used > m.control_length) control_used = m.control_length;
        if (control_used < h.length || !copy_to_user(reinterpret_cast<void*>(m.control), control, control_used)) return -EFAULT;
    }
    int32_t output_flags = control_truncated ? kMsgCTrunc : 0;
    if (m.name) {
        const uint16_t family = 1; // unnamed AF_UNIX endpoint
        uint64_t n = m.name_length < sizeof(family) ? m.name_length : sizeof(family);
        if ((n && !copy_to_user(reinterpret_cast<void*>(m.name), &family, n)) ||
            !put(msg + offsetof(Header, name_length), uint32_t(sizeof(family)))) return -EFAULT;
    }
    if (!put(msg + offsetof(Header, control_length), control_used) ||
        !put(msg + offsetof(Header, flags), output_flags)) return -EFAULT;
    // All actual data/control/name/header outputs succeeded. Only now
    // publish all reserved ordinary descriptors, with their final flags.
    int64_t committed = received.commit();
    return committed < 0 ? ret(committed) : r;
}

int64_t do_connect(uint64_t fd, uint64_t addr, uint64_t length) {
    if (unix::is_unix(fd)) {
        char name[unix::kMaxName];
        uint32_t n;
        if (!unix_name(addr, length, name, n)) return -EINVAL;
        int64_t r = unix::connect(fd, name, n, !nonblocking(fd));
        return r == kErrNotFound ? -ECONNREFUSED : r == kErrBusy ? -EAGAIN : ret(r);
    }
    SocketView s(fd);
    if (!s) return -ENOTSOCK;
    uint32_t ip;
    uint16_t port;
    if (!read_address(addr, length, ip, port)) return -EAFNOSUPPORT;
    if (s->kind == kUdpNew || s->kind == kUdp) {  // only remembers where send() goes
        if (int64_t e = ensure_udp(s, 0)) return e;
        s->ip = ip, s->port = port, s->connected = 1;
        return sys::fd_update_socket(s.ref, s.state) ? 0 : -EBADF;
    }
    if (s->kind != kTcpNew) return -EINVAL;  // EISCONN
    // Blocking even for O_NONBLOCK sockets: the connection is up (or refused) when this returns.
    int64_t made = replace_socket(s, 40, ip, port);
    if (made < 0) return made == kErrInterrupted ? -EINTR : made == kErrBadFd ? -EBADF : -ECONNREFUSED;
    return 0;
}

int64_t do_bind(uint64_t fd, uint64_t addr, uint64_t length) {
    if (unix::is_unix(fd)) {
        char name[unix::kMaxName];
        uint32_t n;
        if (!unix_name(addr, length, name, n)) return -EINVAL;
        int64_t r = unix::bind(fd, name, n);
        return r == kErrExists ? -98 /* EADDRINUSE */ : ret(r);
    }
    SocketView s(fd);
    if (!s) return -ENOTSOCK;
    uint32_t ip;
    uint16_t port;
    if (!read_address(addr, length, ip, port)) return -EAFNOSUPPORT;
    if (s->kind == kUdpNew) return ensure_udp(s, port);
    s->port = port;
    return sys::fd_update_socket(s.ref, s.state) ? 0 : -EBADF;
}

int64_t do_listen(uint64_t fd) {
    if (unix::is_unix(fd)) return ret(unix::listen(fd));
    SocketView s(fd);
    if (!s) return -ENOTSOCK;
    if (s->kind != kTcpNew) return -EINVAL;
    uint16_t port = s->port;
    int64_t made = replace_socket(s, 41, port);
    return made < 0 ? (made == kErrBadFd ? -EBADF : -EBUSY) : 0;
}

int64_t do_accept(uint64_t fd, uint64_t addr, uint64_t length_ptr, uint64_t flags) {
    if (unix::is_unix(fd)) {
        FdReservation accepted;
        int64_t r = unix::accept(fd, uint32_t(flags), !nonblocking(fd), accepted);
        if (r < 0) return r == kErrBusy ? -EAGAIN : ret(r);
        int64_t e = unix_address_out(addr, length_ptr, "", 0);
        if (e < 0) return e;
        e = accepted.commit();
        return e < 0 ? ret(e) : r;
    }
    SocketView s(fd);
    if (!s || s->kind != kTcp) return -EINVAL;
    if (would_block(fd, vfs::kPollIn)) return -EAGAIN;
    uint32_t capacity = 0;
    if (addr && (!length_ptr || !get(length_ptr, capacity))) return -EFAULT;
    // Native backend supplies actual accepted peer data at publication.
    // No user-memory round trip for descriptor flags or socket metadata.
    FdRef accepted;
    int64_t made = net_install(42, fd, 0, nullptr, &s.ref, sys::linux_fd_flags(uint32_t(flags)), accepted);
    if (made < 0) return ret(made);
    Process::LinuxSocket peer{};
    if (!sys::fd_snapshot(accepted, nullptr, nullptr, &peer)) return -EBADF;
    if (addr && capacity >= 8) {
        int64_t e = write_address(addr, length_ptr, peer.ip, peer.port);
        if (e < 0) { fd_close_exact(accepted); return e; }
    }
    return made;
}

int64_t unix_simple(uint64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, bool sending) {
    // send/recv (no control data) on an AF_UNIX socket, through the message path.
    struct {
        uint64_t name;
        uint32_t name_length, pad0;
        uint64_t iov, iov_count, control, control_length;
        int32_t flags, pad1;
    } m{};
    (void)m;
    bool block = !nonblocking(fd) && !(flags & 0x40);
    uint64_t total = length > 128 * 1024 ? 128 * 1024 : length;
    auto* data = static_cast<uint8_t*>(heap::alloc(total ? total : 1));
    if (!data) return -ENOMEM;
    int64_t r;
    if (sending) {
        r = copy_from_user(data, reinterpret_cast<void*>(buffer), total) ? unix::send_message(fd, data, total, nullptr, 0, block)
                                                                        : kErrBadAddress;
        if (r == kErrBrokenPipe && !(flags & 0x4000)) signal(self()->pid, kSigPipe);
    } else {
        bool control_truncated = false;
        r = unix::receive_message(fd, data, total, nullptr, 0, 0, block, flags & 2, control_truncated);
        if (r > 0 && !copy_to_user(reinterpret_cast<void*>(buffer), data, uint64_t(r))) r = kErrBadAddress;
    }
    heap::free(data);
    return r == kErrBusy ? -EAGAIN : ret(r);
}

int64_t held_socket_ready(const SocketView& socket, uint32_t events, bool dontwait = false) {
    uint8_t flags;
    if (!sys::fd_snapshot(socket.ref, &flags, nullptr, nullptr)) return -EBADF;
    if (!dontwait && !(flags & kNonBlock)) return 0;
    uint32_t ready = vfs::poll(socket.ref.file, events);
    return ready & (events | vfs::kPollHup) ? 0 : -EAGAIN;
}

int64_t do_sendto(uint64_t fd, uint64_t buffer, uint64_t length, uint64_t addr, uint64_t addr_length) {
    SocketView s(fd);
    if (!s) return do_write(fd, buffer, length);  // send() on something else
    if (s->kind == kTcp) {
        if (int64_t e = held_socket_ready(s, vfs::kPollOut)) return e;
        int64_t r = sys::write_held_file(s.ref.file, buffer, length);
        if (r == kErrBrokenPipe) signal(self()->pid, kSigPipe);
        return ret(r);
    }
    if (s->kind == kTcpNew) return -ENOTCONN;
    if (int64_t e = ensure_udp(s, 0)) return e;
    uint32_t ip = s->ip;
    uint16_t port = s->port;
    if (addr && !read_address(addr, addr_length, ip, port)) return -EAFNOSUPPORT;
    if (!addr && !s->connected) return -ENOTCONN;
    return ret(net_with_input(s, 44, ip, port, buffer, length));
}

int64_t do_recvfrom(uint64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t addr, uint64_t length_ptr) {
    SocketView s(fd);
    bool dontwait = flags & 0x40;
    if (s && s->kind == kTcp) {
        if (int64_t e = held_socket_ready(s, vfs::kPollIn, dontwait)) return e;
        int64_t r = sys::read_held_file(s.ref.file, buffer, length);
        if (r >= 0 && addr) write_address(addr, length_ptr, s->ip, s->port);
        return r == kErrBusy ? -EAGAIN : ret(r);
    }
    if (!s) {
        if (dontwait && !nonblocking(fd)) {
            vfs::File* f = take(fd);
            if (!f) return -EBADF;
            uint32_t r = vfs::poll(f, vfs::kPollIn);
            vfs::close(f);
            if (!(r & (vfs::kPollIn | vfs::kPollHup))) return -EAGAIN;
        }
        return do_read(fd, buffer, length);
    }
    if (s->kind == kTcpNew) return -ENOTCONN;
    if (int64_t e = ensure_udp(s, 0)) return e;
    if (int64_t e = held_socket_ready(s, vfs::kPollIn, dontwait)) return e;
    uint32_t capacity = 0;
    if (addr && length_ptr) get(length_ptr, capacity);
    bool want_from = addr && capacity >= 8;
    int64_t n = net_with_input(s, 45, buffer, length, want_from ? addr : 0, 0);
    if (n < 0) return ret(n);
    if (want_from) {
        uint32_t raw[2];
        if (copy_from_user(raw, reinterpret_cast<void*>(addr), 8)) write_address(addr, length_ptr, raw[0], uint16_t(raw[1]));
    }
    return n;
}

struct MsgHeader {
    uint64_t name;
    uint32_t name_length, pad0;
    uint64_t iov, iov_count, control, control_length;
    int32_t flags, pad1;
};

int64_t do_msg(uint64_t fd, uint64_t msg, uint64_t flags, bool sending) {
    if (unix::is_unix(fd)) return unix_message(fd, msg, flags, sending);
    MsgHeader m;
    if (!get(msg, m)) return -EFAULT;
    if (m.iov_count == 0) return 0;
    Iovec v;
    if (!get(m.iov, v)) return -EFAULT;
    if (m.iov_count > 1) {  // only the first buffer: enough for DNS and the like
        Iovec w;
        for (uint64_t i = 1; i < m.iov_count; ++i)
            if (get(m.iov + i * sizeof(Iovec), w) && w.length) return -EOPNOTSUPP;
    }
    if (sending) return do_sendto(fd, v.base, v.length, m.name, m.name_length);
    int64_t r = do_recvfrom(fd, v.base, v.length, flags, m.name, m.name ? msg + 8 : 0);
    if (r >= 0) {
        uint64_t zero = 0;
        put(msg + offsetof(MsgHeader, control_length), zero);
        int32_t no_flags = 0;
        put(msg + offsetof(MsgHeader, flags), no_flags);
    }
    return r;
}

int64_t do_sockopt(uint64_t fd, uint64_t level, uint64_t name, uint64_t value, uint64_t length_ptr) {
    if (unix::is_unix(fd)) {
        if (!value || !length_ptr) return 0;
        if (level == 1 && name == 17) {  // SO_PEERCRED: pid, uid, gid
            uint32_t pid = 0;
            unix::peer_credentials(fd, pid);
            uint32_t cred[3] = {pid, 0, 0}, twelve = 12;
            return copy_to_user(reinterpret_cast<void*>(value), cred, 12) && put(length_ptr, twelve) ? 0 : -EFAULT;
        }
        int32_t v = level == 1 && (name == 7 || name == 8) ? 256 * 1024 : 0;
        uint32_t four = 4;
        return put(value, v) && put(length_ptr, four) ? 0 : -EFAULT;
    }
    SocketView s(fd);
    if (!s) return -ENOTSOCK;
    if (!value || !length_ptr) return 0;
    int32_t v = 0;
    if (level == 1 && name == 3) v = (s->kind == kTcp || s->kind == kTcpNew) ? 1 : 2;  // SO_TYPE
    if (level == 1 && (name == 7 || name == 8)) v = 128 * 1024;                     // SO_SNDBUF / SO_RCVBUF
    uint32_t four = 4;
    return put(value, v) && put(length_ptr, four) ? 0 : -EFAULT;  // SO_ERROR and the rest: 0
}

int64_t do_sockname(uint64_t fd, uint64_t addr, uint64_t length_ptr, bool peer) {
    if (unix::is_unix(fd)) {
        char name[unix::kMaxName];
        uint32_t n = 0;
        unix::name_of(fd, peer, name, n);
        return unix_address_out(addr, length_ptr, name, n);
    }
    SocketView s(fd);
    if (!s) return -ENOTSOCK;
    if (peer && !s->connected) return -ENOTCONN;
    return write_address(addr, length_ptr, peer ? s->ip : 0, peer ? s->port : 0);
}

// ---------------------------------------------------------------- threads

struct CloneStart {
    Process* process;
    SyscallFrame frame;
    uint64_t tls;
    uint64_t clear_tid;
    bool set_tls;
};

void clone_main(uint64_t arg) {
    auto* c = reinterpret_cast<CloneStart*>(arg);
    SyscallFrame frame = c->frame;
    sched::Thread* t = sched::current();
    if (c->set_tls) {
        t->fs_base = c->tls;
#if !NEKO_HOSTED
        __asm__ volatile("wrmsr" : : "c"(0xC0000100u), "a"(uint32_t(c->tls)), "d"(uint32_t(c->tls >> 32)));
#endif
    }
    t->clear_tid = c->clear_tid;
    heap::free(c);
    check_killed();
    __asm__ volatile("fxrstor %0" : : "m"(proc::detail::g_clean_fpu));
    neko_enter_user_frame(&frame);
}

int64_t do_clone(SyscallFrame* f, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
    constexpr uint64_t CLONE_VM = 0x100, CLONE_THREAD = 0x10000, CLONE_SETTLS = 0x80000, CLONE_PARENT_SETTID = 0x100000,
                       CLONE_CHILD_CLEARTID = 0x200000, CLONE_CHILD_SETTID = 0x1000000;
    constexpr uint64_t CLONE_VFORK = 0x4000;
    if (stack >= kUserEnd || tls >= kUserEnd) return -EINVAL;
    if (!(flags & CLONE_THREAD)) {
        // A new process (fork, or posix_spawn's CLONE_VM | CLONE_VFORK): its own copy of the memory. With
        // CLONE_VFORK the parent waits until the child execs or exits, so sharing would not be noticed.
        int64_t pid = fork_current(f, stack, flags & CLONE_VFORK);
        if (pid > 0 && (flags & CLONE_PARENT_SETTID)) put(parent_tid, int32_t(pid));
        return ret(pid);
    }
    if (!(flags & CLONE_VM)) return -EINVAL;
    Process* p = self();
    {
        sync::ScopedLock guard(proc::detail::g_lock);
        if (p->exiting) return -EINTR;
        if (p->threads >= kMaxThreads) return -EAGAIN;
        ++p->threads;
    }
    auto* c = static_cast<CloneStart*>(heap::alloc(sizeof(CloneStart)));
    if (!c) {
        sync::ScopedLock guard(proc::detail::g_lock);
        --p->threads;
        return -ENOMEM;
    }
    c->process = p;
    c->frame = *f;
    c->frame.rax = 0;
    if (stack) c->frame.rsp = stack;
    c->tls = tls;
    c->set_tls = flags & CLONE_SETTLS;
    c->clear_tid = (flags & CLONE_CHILD_CLEARTID) ? child_tid : 0;
    proc::detail::init_clean_fpu();
    uint32_t tid = sched::spawn_for(p, reinterpret_cast<const char*>(p->name), &clone_main, reinterpret_cast<uint64_t>(c));
    if (!tid) {
        heap::free(c);
        sync::ScopedLock guard(proc::detail::g_lock);
        --p->threads;
        return -ENOMEM;
    }
    int32_t t32 = int32_t(tid);
    if (flags & CLONE_PARENT_SETTID) put(parent_tid, t32);
    if (flags & CLONE_CHILD_SETTID) put(child_tid, t32);  // same address space: the child sees it too
    return tid;
}

int64_t do_futex(uint64_t address, uint64_t op, uint64_t value, uint64_t timeout, uint64_t address2) {
    uint32_t cmd = uint32_t(op & 0x7F);
    switch (cmd) {
        case 0:    // FUTEX_WAIT (relative timeout)
        case 9: {  // FUTEX_WAIT_BITSET (absolute)
            uint64_t ms = 0;
            if (timeout) {
                Timespec t;
                if (!get(timeout, t)) return -EFAULT;
                if (cmd == 9) {
                    Timespec now = clock_now((op & 256) ? 0 : 1);
                    int64_t diff = (t.sec - now.sec) * 1000 + (t.nsec - now.nsec) / 1000000;
                    if (diff <= 0) return -ETIMEDOUT;
                    ms = uint64_t(diff);
                } else {
                    ms = ms_of(t);
                    if (ms == 0) return -ETIMEDOUT;
                }
            }
            int64_t r = sys::sys_futex_wait(address, uint32_t(value), ms);
            if (r == kErrBusy) return -EAGAIN;
            return ret(r);
        }
        case 1:   // FUTEX_WAKE
        case 10:  // FUTEX_WAKE_BITSET
            return ret(sys::sys_futex_wake(address, value));
        case 3:    // FUTEX_REQUEUE
        case 4: {  // FUTEX_CMP_REQUEUE: everybody wakes up instead (spurious wake-ups are allowed)
            int64_t a = sys::sys_futex_wake(address, ~0u);
            sys::sys_futex_wake(address2, value);
            return ret(a);
        }
    }
    return -ENOSYS;
}

// ---------------------------------------------------------------- signals (recorded only)

constexpr uint64_t SA_SIGINFO = 4, SA_RESTORER = 0x04000000, SA_RESTART = 0x10000000, SA_NODEFER = 0x40000000,
                   SA_RESETHAND = 0x80000000;

int64_t do_sigaction(uint64_t sig, uint64_t act, uint64_t old) {
    if (sig == 0 || sig > 64) return -EINVAL;
    if (sig > kMaxSignal) return 0;  // real-time signals: accepted, never raised here
    Process* p = self();
    struct Action {
        uint64_t handler, flags, restorer, mask;
    } a{};
    if (old) {
        Action o{p->linux_actions[sig][0], p->linux_actions[sig][1], p->linux_actions[sig][2], p->linux_actions[sig][3]};
        if (!put(old, o)) return -EFAULT;
    }
    if (!act) return 0;
    if (sig == kSigKill || sig == 19) return -EINVAL;
    if (!get(act, a)) return -EFAULT;
    if (a.handler > 1 && (a.handler >= kUserEnd || !(a.flags & SA_RESTORER) || a.restorer >= kUserEnd)) return -EINVAL;
    sync::ScopedLock guard(proc::detail::g_lock);
    p->linux_actions[sig][0] = a.handler;
    p->linux_actions[sig][1] = a.flags;
    p->linux_actions[sig][2] = a.restorer;
    p->linux_actions[sig][3] = a.mask;
    p->sig_handlers[sig] = a.handler;  // 0 default, 1 ignore, else a handler (delivered by linux::deliver)
    return 0;
}

// ---- the signal frame (Linux x86_64 rt_sigframe)

struct SigContext {  // struct sigcontext: the order of glibc/musl's gregs[]
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
};
struct UContext {
    uint64_t flags, link;
    uint64_t stack_sp;
    int32_t stack_flags, pad;
    uint64_t stack_size;
    SigContext mcontext;
    uint64_t sigmask;
};
struct SigInfo {
    int32_t signo, errno_, code, pad;
    uint8_t rest[112];
};
struct SigFrame {
    uint64_t restorer;  // where the handler returns: sa_restorer (musl's __restore_rt → rt_sigreturn)
    UContext uc;
    SigInfo info;
};
static_assert(sizeof(SigContext) == 256 && sizeof(UContext) == 304 && sizeof(SigInfo) == 128, "Linux layouts");

// Nekotia's mask: bit n = signal n. Linux's: bit n - 1.
uint64_t to_linux_mask(uint32_t m) { return uint64_t(m) >> 1; }
uint32_t from_linux_mask(uint64_t m) { return uint32_t(m << 1) & ~((1u << kSigKill) | (1u << 19)); }

template <typename Frame>
bool deliver_frame(Frame* f, uint32_t sig) {
    Process* p = self();
    sched::Thread* t = sched::current();
    uint64_t handler = p->linux_actions[sig][0], flags = p->linux_actions[sig][1];
    if (handler <= 1) return true;
    auto* fx = reinterpret_cast<uint8_t*>(f) - 512;  // the interrupted code's FPU image (syscall.S / isr.S)

    uint64_t sp = (f->rsp - 128) & ~63ull;  // below the red zone
    uint64_t fp_at = sp - 512;
    uint64_t frame_at = ((fp_at - sizeof(SigFrame)) & ~15ull) - 8;  // the handler starts as if just called
    SigFrame frame{};
    frame.restorer = p->linux_actions[sig][2];
    SigContext& c = frame.uc.mcontext;
    c.r8 = f->r8, c.r9 = f->r9, c.r10 = f->r10, c.r11 = f->r11, c.r12 = f->r12, c.r13 = f->r13, c.r14 = f->r14;
    c.r15 = f->r15, c.rdi = f->rdi, c.rsi = f->rsi, c.rbp = f->rbp, c.rbx = f->rbx, c.rdx = f->rdx, c.rax = f->rax;
    c.rcx = f->rcx, c.rsp = f->rsp, c.rip = f->rip, c.eflags = f->rflags, c.cs = 0x23, c.ss = 0x1B;
    c.fpstate = fp_at;
    frame.uc.sigmask = to_linux_mask(t->sig_blocked);
    frame.info.signo = int32_t(sig);
    frame.info.code = 0;  // SI_USER
    if (!copy_to_user(reinterpret_cast<void*>(fp_at), fx, 512) ||
        !copy_to_user(reinterpret_cast<void*>(frame_at), &frame, sizeof(frame)))
        return false;

    uint32_t block = from_linux_mask(p->linux_actions[sig][3]);
    if (!(flags & SA_NODEFER)) block |= 1u << sig;
    t->sig_blocked |= block;
    if (flags & SA_RESETHAND) {
        p->linux_actions[sig][0] = 0;
        p->sig_handlers[sig] = 0;
    }
    f->rip = handler;
    f->rsp = frame_at;
    f->rdi = sig;
    f->rsi = frame_at + offsetof(SigFrame, info);
    f->rdx = frame_at + offsetof(SigFrame, uc);
    f->rax = 0;
    f->rflags &= ~0x400ull;  // DF clear for the handler
    return true;
}

// rt_sigreturn: rsp points at the ucontext (the handler's ret took the restorer address).
int64_t do_sigreturn(SyscallFrame* f) {
    UContext uc;
    if (!get(f->rsp, uc)) exit_current(kKilledBase + kSigSegv);
    const SigContext& c = uc.mcontext;
    if (c.rip >= kUserEnd || c.rsp >= kUserEnd) exit_current(kKilledBase + kSigSegv);
    f->r8 = c.r8, f->r9 = c.r9, f->r10 = c.r10, f->r11 = c.r11, f->r12 = c.r12, f->r13 = c.r13, f->r14 = c.r14;
    f->r15 = c.r15, f->rdi = c.rdi, f->rsi = c.rsi, f->rbp = c.rbp, f->rbx = c.rbx, f->rdx = c.rdx, f->rax = c.rax;
    f->rcx = c.rcx, f->rsp = c.rsp, f->rip = c.rip;
    f->rflags = (c.eflags & 0xDD5) | 0x202;
    if (c.fpstate && c.fpstate < kUserEnd) {
        uint8_t fx[512];
        if (copy_from_user(fx, reinterpret_cast<void*>(c.fpstate), 512)) {
            reinterpret_cast<uint32_t*>(fx)[6] &= 0xFFFF;  // MXCSR: no reserved bits (fxrstor would fault)
            mem::copy(reinterpret_cast<uint8_t*>(f) - 512, fx, 512);
        }
    }
    sched::current()->sig_blocked = from_linux_mask(uc.sigmask);
    return int64_t(c.rax);
}

int64_t do_sigprocmask(uint64_t how, uint64_t set, uint64_t old) {
    sched::Thread* t = sched::current();
    uint64_t current = uint64_t(t->sig_blocked) >> 1;  // Nekotia: bit n = signal n; Linux: bit n-1
    if (old && !put(old, current)) return -EFAULT;
    if (!set) return 0;
    uint64_t s;
    if (!get(set, s)) return -EFAULT;
    uint64_t next = how == 0 ? current | s : how == 1 ? current & ~s : s;  // BLOCK, UNBLOCK, SETMASK
    next &= ~((1ull << (kSigKill - 1)) | (1ull << 18));                    // KILL and STOP cannot be blocked
    t->sig_blocked = uint32_t(next << 1);
    return 0;
}

// ---------------------------------------------------------------- misc

int64_t do_uname(uint64_t out) {
    char u[6][65] = {};
    str::copy(u[0], "Linux", 65);
    str::copy(u[1], "nekotia", 65);
    str::copy(u[2], "6.1.0-nekotia", 65);
    str::copy(u[3], "#1 Nekotia (Linux compatibility)", 65);
    str::copy(u[4], "x86_64", 65);
    str::copy(u[5], "(none)", 65);
    return copy_to_user(reinterpret_cast<void*>(out), u, sizeof(u)) ? 0 : -EFAULT;
}

int64_t do_rlimit(uint64_t resource, uint64_t old) {
    if (!old) return 0;
    uint64_t lim[2] = {~0ull, ~0ull};
    if (resource == 3) lim[0] = lim[1] = kUserStackSize;  // RLIMIT_STACK
    if (resource == 7) lim[0] = lim[1] = kMaxFiles;       // RLIMIT_NOFILE
    return copy_to_user(reinterpret_cast<void*>(old), lim, sizeof(lim)) ? 0 : -EFAULT;
}

int64_t do_sysinfo(uint64_t out) {
    struct {
        int64_t uptime;
        uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        uint16_t procs, pad;
        uint32_t pad2;
        uint64_t totalhigh, freehigh;
        uint32_t mem_unit;
        char pad3[4];
    } s{};
    s.uptime = int64_t(time::uptime_ms() / 1000);
    s.freeram = pmm::free_pages() * pmm::kPageSize;
    s.totalram = s.freeram + heap::total_bytes();
    s.procs = 1;
    s.mem_unit = 1;
    return put(out, s) ? 0 : -EFAULT;
}

int64_t do_getrandom(uint64_t buffer, uint64_t length) {
    uint8_t chunk[256];
    uint64_t done = 0;
    while (done < length) {
        uint64_t n = length - done < sizeof(chunk) ? length - done : sizeof(chunk);
        random_bytes(chunk, n);
        if (!copy_to_user(reinterpret_cast<uint8_t*>(buffer) + done, chunk, n)) return done ? int64_t(done) : -EFAULT;
        done += n;
    }
    return int64_t(length);
}

int64_t do_wait4(int64_t pid, uint64_t status_ptr, uint64_t options) {
    int64_t code = 0;
    int64_t r = wait_child(pid > 0 ? pid : -1, options & 1, code);  // process groups: any child
    if (r <= 0) return r == 0 ? 0 : ret(r);
    // Killed by a signal (128 + n from a fault, kill, Ctrl+C): reported as that signal.
    int32_t status = code > 128 && code < 128 + 32 ? int32_t(code - 128) : int32_t((code & 0xFF) << 8);
    if (status_ptr && !put(status_ptr, status)) return -EFAULT;
    return r;
}

// execve: path, argv and envp copied into the kernel, then the image is replaced. 1 = enter it (iretq).
int64_t do_execve(SyscallFrame* f, uint64_t path, uint64_t argv, uint64_t envp, bool& entered) {
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(-100, path, p)) return ret(e);
    if (str::equals(p, "/proc/self/exe")) str::copy(p, self()->exe, sizeof(p));
    constexpr uint32_t kMax = 256;
    constexpr uint64_t kBytes = 32 * 1024;
    auto* buffer = static_cast<char*>(heap::alloc(kBytes));
    auto* pointers = static_cast<const char**>(heap::alloc(sizeof(char*) * kMax * 2));
    if (!buffer || !pointers) {
        heap::free(buffer);
        heap::free(pointers);
        return -ENOMEM;
    }
    uint64_t used = 0;
    uint32_t counts[2] = {0, 0};
    int64_t error = 0;
    for (int list = 0; list < 2 && !error; ++list) {
        uint64_t array = list == 0 ? argv : envp;
        for (uint32_t i = 0; array && !error; ++i) {
            uint64_t ptr;
            if (!get(array + i * 8, ptr)) {
                error = -EFAULT;
                break;
            }
            if (!ptr) break;
            if (counts[0] + counts[1] >= kMax) {
                error = -E2BIG;
                break;
            }
            int64_t n = copy_string(reinterpret_cast<const void*>(ptr), buffer + used, kBytes - used);
            if (n < 0) {
                error = n == kErrBadArgument ? -E2BIG : -EFAULT;
                break;
            }
            pointers[list * kMax + counts[list]++] = buffer + used;
            used += uint64_t(n) + 1;
        }
    }
    if (!error) {
        if (counts[0] == 0) {  // argv[0] at least
            pointers[0] = p;
            counts[0] = 1;
        }
        int64_t r = exec_current(f, p, pointers, counts[0], pointers + kMax, counts[1]);
        if (r == 0) entered = true;
        else error = r == kErrBusy ? -EAGAIN : ret(r);
    }
    heap::free(buffer);
    heap::free(pointers);
    return error;
}

int64_t do_readlink(int64_t dirfd, uint64_t path, uint64_t buffer, uint64_t size) {
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(dirfd, path, p)) return ret(e);
    if (!str::equals(p, "/proc/self/exe")) return -EINVAL;  // no symbolic links anywhere else
    uint64_t n = str::length(self()->exe);
    if (n > size) n = size;
    return copy_to_user(reinterpret_cast<void*>(buffer), self()->exe, n) ? int64_t(n) : -EFAULT;
}

int64_t do_access(int64_t dirfd, uint64_t path) {
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(dirfd, path, p)) return ret(e);
    if (str::equals(p, "/dev/urandom") || str::equals(p, "/dev/random")) return 0;
    vfs::Stat st;
    return ret(vfs::stat(p, st));
}

int64_t do_path_op(int64_t dirfd, uint64_t path, int64_t (*op)(const char*)) {
    char p[vfs::kMaxPath];
    if (int64_t e = path_at(dirfd, path, p)) return ret(e);
    return ret(op(p));
}

int64_t do_rename(int64_t from_dir, uint64_t from, int64_t to_dir, uint64_t to) {
    char a[vfs::kMaxPath], b[vfs::kMaxPath];
    if (int64_t e = path_at(from_dir, from, a)) return ret(e);
    if (int64_t e = path_at(to_dir, to, b)) return ret(e);
    return ret(vfs::rename(a, b));
}

int64_t mkdir_op(const char* p) { return vfs::mkdir(p); }
int64_t remove_op(const char* p) { return vfs::remove(p); }
int64_t chdir_op(const char* p) { return vfs::chdir(p); }

int64_t do_pipe(uint64_t out, uint64_t flags) {
    return ret(sys::sys_pipe(out, sys::linux_fd_flags(uint32_t(flags))));
}

int64_t do_dup3(uint64_t fd, uint64_t target, uint64_t flags) {
    if (fd == target) return -EINVAL;
    return ret(sys::duplicate_to(fd, target, sys::linux_fd_flags(uint32_t(flags)) & kCloexec));
}

int64_t do_dup(uint64_t fd) { return ret(sys::sys_dup(fd)); }

int64_t do_dup2(uint64_t fd, uint64_t target) { return ret(sys::sys_dup2(fd, target)); }

int64_t do_close(uint64_t fd) { return ret(sys::sys_close(fd)); }

int64_t do_sleep(uint64_t request, uint64_t remaining) {
    Timespec t;
    if (!get(request, t)) return -EFAULT;
    if (t.sec < 0 || t.nsec < 0 || t.nsec >= 1000000000) return -EINVAL;
    sched::sleep_ms(ms_of(t));
    if (remaining) put(remaining, Timespec{0, 0});
    return sched::killed() ? -EINTR : 0;
}

int64_t do_clock_sleep(uint64_t clock, uint64_t flags, uint64_t request, uint64_t remaining) {
    Timespec t;
    if (!get(request, t)) return -EFAULT;
    if (flags & 1) {  // TIMER_ABSTIME
        Timespec now = clock_now(clock);
        int64_t diff = (t.sec - now.sec) * 1000 + (t.nsec - now.nsec) / 1000000;
        if (diff > 0) sched::sleep_ms(uint64_t(diff));
        return 0;
    }
    return do_sleep(request, remaining);
}

}  // namespace

// ---------------------------------------------------------------- public

void random_bytes(void* out, uint64_t length) {
    auto* o = static_cast<uint8_t*>(out);
    sync::ScopedLock guard(g_rng.lock);
    if (!g_rng.seeded || (g_rng.counter & 0xFFFF) == 0) stir();
    g_rng.key[1] ^= uint32_t(cpu::read_tsc());
    uint32_t block[16];
    while (length) {
        chacha_block(g_rng.key, g_rng.counter++, block);
        uint64_t n = length < 64 ? length : 64;
        mem::copy(o, block, n);
        o += n;
        length -= n;
    }
    chacha_block(g_rng.key, g_rng.counter++, block);  // fast key erasure: the next key is not the last output
    mem::copy(g_rng.key, block, 32);
}

void thread_exiting() {
    sched::Thread* t = sched::current();
    if (!t || !t->clear_tid) return;
    int32_t zero = 0;
    put(t->clear_tid, zero);
    sys::sys_futex_wake(t->clear_tid, 1);
    t->clear_tid = 0;
}

bool deliver(SyscallFrame* f, uint32_t sig) { return deliver_frame(f, sig); }
bool deliver(crash::CpuState* f, uint32_t sig) { return deliver_frame(f, sig); }

uint64_t dispatch(SyscallFrame* f) {
    uint64_t a = f->rdi, b = f->rsi, c = f->rdx, d = f->r10, e = f->r8, g = f->r9;
    uint64_t number = f->rax;
    int64_t r = -ENOSYS;
    if (number == 15) {  // rt_sigreturn: the interrupted context comes back whole
        do_sigreturn(f);
        check_killed();
        sig::deliver(f);  // another signal may be waiting
        return 1;
    }
    switch (f->rax) {
        case 0: r = do_read(a, b, c); break;
        case 1: r = do_write(a, b, c); break;
        case 2: r = do_open(-100, a, b); break;
        case 3: r = do_close(a); break;
        case 4: case 6: r = do_stat_path(-100, a, b, 0); break;  // stat, lstat (no symbolic links)
        case 5: r = do_fstat(a, b); break;
        case 7: r = do_poll(a, b, int64_t(c) < 0 ? ~0ull : c); break;
        case 8: r = ret(sys::sys_seek(a, b, c)); break;
        case 9: r = do_mmap(a, b, c, d, int64_t(e), g); break;
        case 10: r = do_mprotect(a, b, c); break;
        case 11: r = do_munmap(a, b); break;
        case 12: r = do_brk(a); break;
        case 13: r = do_sigaction(a, b, c); break;
        case 14: r = do_sigprocmask(a, b, c); break;
        case 16: r = do_ioctl(a, b, c); break;
        case 17: r = do_pread(a, b, c, int64_t(d), false); break;
        case 18: r = do_pread(a, b, c, int64_t(d), true); break;
        case 19: r = do_iov(a, b, c, false); break;
        case 20: r = do_iov(a, b, c, true); break;
        case 21: r = do_access(-100, a); break;
        case 22: r = do_pipe(a, 0); break;
        case 23: {  // select: timeval
            uint64_t ms = ~0ull;
            if (e) {
                int64_t tv[2];
                if (!get(e, tv)) {
                    r = -EFAULT;
                    break;
                }
                ms = uint64_t(tv[0]) * 1000 + uint64_t(tv[1] + 999) / 1000;
            }
            r = do_select(a, b, c, d, ms);
            break;
        }
        case 24: sched::yield(); r = 0; break;
        case 25: r = -ENOMEM; break;  // mremap: musl copies instead
        case 28: r = 0; break;        // madvise
        case 32: r = do_dup(a); break;
        case 33: r = do_dup2(a, b); break;
        case 35: r = do_sleep(a, b); break;
        case 39: r = self()->pid; break;
        case 41: r = do_socket(a, b, c); break;
        case 42: r = do_connect(a, b, c); break;
        case 43: r = do_accept(a, b, c, 0); break;
        case 44: r = unix::is_unix(a) ? unix_simple(a, b, c, d, true) : do_sendto(a, b, c, e, g); break;
        case 45: r = unix::is_unix(a) ? unix_simple(a, b, c, d, false) : do_recvfrom(a, b, c, d, e, g); break;
        case 46: r = do_msg(a, b, c, true); break;
        case 47: r = do_msg(a, b, c, false); break;
        case 53: {  // socketpair
            if (a != 1) {
                r = -EOPNOTSUPP;
                break;
            }
            uint64_t kind = b & 0xF;
            if ((kind != 1 && kind != 2 && kind != 5) || (b & ~(0xFull | 0x800ull | 0x80000ull)) || c) {
                r = -EINVAL;
                break;
            }
            FdReservation reserved;
            r = ret(unix::pair(int(kind), uint32_t(b), reserved));
            if (r == 0) {
                int32_t fds[2] = {reserved.fd(0), reserved.fd(1)};
                if (!copy_to_user(reinterpret_cast<void*>(d), fds, sizeof(fds))) r = -EFAULT;
                else r = ret(reserved.commit());
            }
            break;
        }
        case 48: {
            if (unix::is_unix(a)) {
                r = ret(unix::shutdown(a, int(b)));
                break;
            }
            SocketView s(a);
            r = !s ? -ENOTSOCK : s->kind != kTcp ? 0 : (b >= 1 ? ret(net_with_input(s, 48)) : 0);
            break;
        }
        case 49: r = do_bind(a, b, c); break;
        case 50: r = do_listen(a); break;
        case 51: r = do_sockname(a, b, c, false); break;
        case 52: r = do_sockname(a, b, c, true); break;
        case 54: r = SocketView(a) || unix::is_unix(a) ? 0 : -ENOTSOCK; break;  // setsockopt: accepted, ignored
        case 55: r = do_sockopt(a, b, c, d, e); break;
        case 56: r = do_clone(f, a, b, c, d, e); break;
        case 57: r = ret(fork_current(f, 0, false)); break;  // fork
        case 58: r = ret(fork_current(f, 0, true)); break;   // vfork: a copy, the parent waits for exec/exit
        case 59: case 322: {                                 // execve, execveat (AT_FDCWD only)
            bool entered = false;
            r = f->rax == 59 ? do_execve(f, a, b, c, entered) : do_execve(f, b, c, d, entered);
            if (entered) {
                check_killed();
                return 1;  // every register of the new program, by iretq
            }
            break;
        }
        case 60:  // exit: this thread
            thread_exiting();
            {
                Process* p = self();
                bool last;
                {
                    sync::ScopedLock guard(proc::detail::g_lock);
                    last = p->threads <= 1;
                }
                if (last) exit_current(int64_t(a & 0xFF));
            }
            sched::exit();
        case 61: r = do_wait4(int64_t(int32_t(a)), b, c); break;
        case 62: r = int32_t(a) == int32_t(self()->pid) || int32_t(a) == 0 ? ret(signal(self()->pid, uint32_t(b)))
                     : int32_t(a) > 0 ? ret(b == 0 ? 0 : signal(uint32_t(a), uint32_t(b))) : -EPERM;
            break;
        case 63: r = do_uname(a); break;
        case 72: r = do_fcntl(a, b, c); break;
        case 73: r = 0; break;  // flock
        case 74: case 75: r = 0; break;  // fsync, fdatasync: the block cache writes back on its own
        case 76: {  // truncate(path)
            int64_t fd = do_open(-100, a, 1);
            if (fd < 0) {
                r = fd;
                break;
            }
            r = ret(sys::sys_truncate(uint64_t(fd), b));
            do_close(uint64_t(fd));
            break;
        }
        case 77: {
            int64_t m;
            r = events::memfd_truncate(a, b, m) ? ret(m) : ret(sys::sys_truncate(a, b));
            break;
        }
        case 78: r = -ENOSYS; break;  // getdents (old): musl uses getdents64
        case 79: {
            int64_t n = sys::sys_getcwd(a, b);
            r = n < 0 ? (n == kErrBadArgument ? -ERANGE : ret(n)) : n + 1;
            break;
        }
        case 80: r = do_path_op(-100, a, chdir_op); break;
        case 81: r = -ENOSYS; break;  // fchdir
        case 82: r = do_rename(-100, a, -100, b); break;
        case 83: r = do_path_op(-100, a, mkdir_op); break;
        case 84: case 87: r = do_path_op(-100, a, remove_op); break;  // rmdir, unlink
        case 85: r = do_open(-100, a, 0x241); break;  // creat
        case 86: case 88: r = -EPERM; break;          // link, symlink
        case 89: r = do_readlink(-100, a, b, c); break;
        case 90: case 91: case 92: case 93: case 94: r = 0; break;  // chmod, fchmod, chown, fchown, lchown
        case 95: {
            r = self()->umask;
            self()->umask = uint32_t(a & 0777);
            break;
        }
        case 96: {  // gettimeofday
            if (a) {
                Timespec t = clock_now(0);
                int64_t tv[2] = {t.sec, t.nsec / 1000};
                r = copy_to_user(reinterpret_cast<void*>(a), tv, 16) ? 0 : -EFAULT;
            } else {
                r = 0;
            }
            break;
        }
        case 97: r = do_rlimit(a, b); break;
        case 98: {  // getrusage
            uint8_t z[144] = {};
            r = copy_to_user(reinterpret_cast<void*>(b), z, sizeof(z)) ? 0 : -EFAULT;
            break;
        }
        case 99: r = do_sysinfo(a); break;
        case 100: {  // times
            int64_t ticks = int64_t(time::uptime_ms() / 10);
            if (a) {
                int64_t t[4] = {ticks, 0, 0, 0};
                copy_to_user(reinterpret_cast<void*>(a), t, sizeof(t));
            }
            r = ticks;
            break;
        }
        case 102: case 104: case 107: case 108: r = 0; break;  // getuid, getgid, geteuid, getegid: root
        case 105: case 106: case 113: case 114: case 116: case 117: case 119: r = 0; break;  // set*id, setgroups
        case 115: r = 0; break;  // getgroups: none
        case 109: r = 0; break;  // setpgid
        case 110: r = self()->parent; break;
        case 111: case 121: case 124: r = self()->pid; break;  // getpgrp, getpgid, getsid
        case 112: r = self()->pid; break;                     // setsid
        case 118: case 120: {  // getresuid, getresgid
            uint32_t z = 0;
            r = put(a, z) && put(b, z) && put(c, z) ? 0 : -EFAULT;
            break;
        }
        case 131: r = 0; break;  // sigaltstack
        case 137: case 138: {    // statfs, fstatfs
            uint64_t s[15] = {0xEF53, 4096, 1 << 20, 1 << 19, 1 << 19, 1 << 16, 1 << 15, 0, 255, 4096, 0, 0, 0, 0, 0};
            r = copy_to_user(reinterpret_cast<void*>(b), s, 120) ? 0 : -EFAULT;
            break;
        }
        case 157: r = 0; break;  // prctl
        case 158:                // arch_prctl
            if (a == 0x1002) {   // ARCH_SET_FS
                if (b >= kUserEnd) {
                    r = -EPERM;
                    break;
                }
                sched::current()->fs_base = b;
#if !NEKO_HOSTED
                __asm__ volatile("wrmsr" : : "c"(0xC0000100u), "a"(uint32_t(b)), "d"(uint32_t(b >> 32)));
#endif
                r = 0;
            } else if (a == 0x1003) {  // ARCH_GET_FS
                r = put(b, sched::current()->fs_base) ? 0 : -EFAULT;
            } else {
                r = -EINVAL;
            }
            break;
        case 160: r = 0; break;  // setrlimit
        case 186: r = sched::current_id(); break;
        case 200: r = ret(signal(self()->pid, uint32_t(b))); break;  // tkill: the whole process
        case 201: {                                                 // time
            int64_t now = clock_now(0).sec;
            if (a) put(a, now);
            r = now;
            break;
        }
        case 202: r = do_futex(a, b, c, d, e); break;
        case 203: r = 0; break;  // sched_setaffinity
        case 204: {              // sched_getaffinity: every CPU
            uint64_t mask = (smp::online_count() >= 64) ? ~0ull : (1ull << smp::online_count()) - 1;
            if (b < 8) {
                r = -EINVAL;
                break;
            }
            r = put(c, mask) ? 8 : -EFAULT;
            break;
        }
        case 213: r = ret(events::epoll_create(0)); break;
        case 291: r = ret(events::epoll_create(uint32_t(a))); break;
        case 233: {  // epoll_ctl
            if (b == 2) r = events::epoll_ctl(a, int(b), int32_t(c), 0, 0); // DEL ignores event pointer
            else {
                if (b != 1 && b != 3) { r = -EINVAL; break; }
                events::EpollEvent ev;
                if (!d || !get(d, ev)) { r = -EFAULT; break; }
                r = events::epoll_ctl(a, int(b), int32_t(c), ev.events, ev.data);
            }
            r = r == kErrNotSupported ? -EPERM : r == kErrLimit ? -28 /* ENOSPC */ : ret(r);
            break;
        }
        case 232: case 281: {  // epoll_wait, epoll_pwait (the mask is not applied)
            if (int32_t(c) <= 0) { r = -EINVAL; break; }
            uint32_t max = uint32_t(c) > 256 ? 256 : uint32_t(c);
            events::EpollEvent ev[256];
            int64_t n = events::epoll_wait(a, ev, max, int32_t(d) < 0 ? ~0ull : uint64_t(int32_t(d)));
            if (n > 0 && !copy_to_user(reinterpret_cast<void*>(b), ev, uint64_t(n) * sizeof(events::EpollEvent))) n = kErrBadAddress;
            r = ret(n);
            break;
        }
        case 283: r = ret(events::timerfd_create(int(a), uint32_t(b))); break;
        case 286: {  // timerfd_settime(fd, flags, new, old)
            Timespec v[4];
            if (!copy_from_user(v, reinterpret_cast<void*>(c), sizeof(Timespec) * 2)) {
                r = -EFAULT;
                break;
            }
            auto timer_ms = [](const Timespec& t, uint64_t& out) {
                if (t.sec < 0 || t.nsec < 0 || t.nsec >= 1000000000) return false;
                // Native millisecond clock: round up rather than reporting
                // an early expiration or turning a nonzero time into disarm.
                uint64_t part = (uint64_t(t.nsec) + 999999) / 1000000;
                if (uint64_t(t.sec) > (~uint64_t(0) - part) / 1000) return false;
                out = uint64_t(t.sec) * 1000 + part;
                return true;
            };
            uint64_t interval, value;
            if (!timer_ms(v[0], interval) || !timer_ms(v[1], value)) { r = -EINVAL; break; }
            uint64_t ov = 0, oi = 0;
            r = ret(events::timerfd_settime(a, b & 1, value, interval, ov, oi));
            if (r == 0 && d) {
                Timespec o[2] = {{int64_t(oi / 1000), int64_t(oi % 1000) * 1000000}, {int64_t(ov / 1000), int64_t(ov % 1000) * 1000000}};
                if (!copy_to_user(reinterpret_cast<void*>(d), o, sizeof(o))) r = -EFAULT;
            }
            break;
        }
        case 287: {
            uint64_t v = 0, i = 0;
            r = ret(events::timerfd_gettime(a, v, i));
            Timespec o[2] = {{int64_t(i / 1000), int64_t(i % 1000) * 1000000}, {int64_t(v / 1000), int64_t(v % 1000) * 1000000}};
            if (r == 0 && !copy_to_user(reinterpret_cast<void*>(b), o, sizeof(o))) r = -EFAULT;
            break;
        }
        case 319: r = ret(events::memfd_create(uint32_t(b))); break;
        case 217: r = do_getdents64(a, b, c); break;
        case 218:
            sched::current()->clear_tid = a;
            r = sched::current_id();
            break;
        case 228: {  // clock_gettime
            Timespec t = clock_now(a);
            r = put(b, t) ? 0 : -EFAULT;
            break;
        }
        case 229: {  // clock_getres
            Timespec t{0, 1000000};
            r = b ? (put(b, t) ? 0 : -EFAULT) : 0;
            break;
        }
        case 230: r = do_clock_sleep(a, b, c, d); break;
        case 231: exit_current(int64_t(a & 0xFF));  // exit_group
        case 234: r = ret(signal(self()->pid, uint32_t(c))); break;  // tgkill
        case 257: r = do_open(int64_t(int32_t(a)), b, c); break;
        case 258: r = do_path_op(int64_t(int32_t(a)), b, mkdir_op); break;
        case 262: r = do_stat_path(int64_t(int32_t(a)), b, c, d); break;
        case 263: r = do_path_op(int64_t(int32_t(a)), b, remove_op); break;  // unlinkat (AT_REMOVEDIR the same)
        case 264: case 316: r = do_rename(int64_t(int32_t(a)), b, int64_t(int32_t(c)), d); break;
        case 267: r = do_readlink(int64_t(int32_t(a)), b, c, d); break;
        case 268: r = 0; break;  // fchmodat
        case 269: case 439: r = do_access(int64_t(int32_t(a)), b); break;
        case 270: {  // pselect6: timespec
            uint64_t ms = timeout_of(e);
            r = do_select(a, b, c, d, ms);
            break;
        }
        case 271: r = do_poll(a, b, timeout_of(c)); break;  // ppoll
        case 273: r = 0; break;                            // set_robust_list
        case 280: r = 0; break;                            // utimensat
        case 288: r = do_accept(a, b, c, d); break;        // accept4
        case 284: r = ret(events::eventfd(a, 0)); break;
        case 290: r = ret(events::eventfd(a, uint32_t(b))); break;
        case 292: r = do_dup3(a, b, c); break;
        case 293: r = do_pipe(a, b); break;
        case 302: r = do_rlimit(b, d); break;  // prlimit64
        case 318: r = do_getrandom(a, b); break;
        case 332: r = -ENOSYS; break;  // statx: musl falls back to fstatat
        case 334: r = -ENOSYS; break;  // rseq
    }
#if defined(NEKO_VKPROBE_VM_TRACE)
    if ((number == 9 || number == 10 || number == 11 || number == 158) && trace_vkloader()) {
        serial::write("[vkvm] "); serial::write_dec(number);
        serial::write(" a="); serial::write_hex(a); serial::write(" b="); serial::write_hex(b);
        if (number == 9 || number == 10) { serial::write(" prot="); serial::write_hex(c); }
        if (number == 9) {
            serial::write(" flags="); serial::write_hex(d); serial::write(" fd="); serial::write_dec(int64_t(e));
            serial::write(" off="); serial::write_hex(g);
        }
        serial::write(" ret="); if (r < 0) serial::write_dec(r); else serial::write_hex(uint64_t(r));
        serial::write("\n");
    }
#endif
    f->rax = uint64_t(r);
    check_killed();
    if (r == -EINTR) {
        // Cut short by a signal whose handler asked for SA_RESTART: the call is made again after the handler.
        Process* p = self();
        uint32_t pending = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~sched::current()->sig_blocked;
        if (pending) {
            uint32_t sig = uint32_t(__builtin_ctz(pending));
            if (p->linux_actions[sig][0] > 1 && (p->linux_actions[sig][1] & SA_RESTART)) {
                f->rax = number;
                f->rip -= 2;  // back onto the syscall instruction
            }
        }
    }
    return sig::deliver(f) ? 1 : 0;
}

}  // namespace neko::linux

namespace neko::proc::detail {
uint64_t linux_random64() {
    uint64_t v;
    linux::random_bytes(&v, sizeof(v));
    return v;
}
}  // namespace neko::proc::detail
