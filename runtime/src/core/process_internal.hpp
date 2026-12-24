// What core/linux.cpp shares with core/process.cpp (not a public interface).
#pragma once

#include <neko/process.hpp>
#include <neko/vfs.hpp>

namespace neko::proc {

// The Linux layer's process calls (core/process.cpp).
int64_t fork_current(const SyscallFrame* f, uint64_t stack, bool vfork);  // the child's pid (it returns 0 there)
int64_t exec_current(SyscallFrame* f, const char* path, const char* const* argv, uint32_t argc, const char* const* envp,
                     uint32_t envc);  // 0: f now enters the new program (return with iretq)
int64_t wait_child(int64_t pid, bool nohang, int64_t& code);  // pid reaped, 0 (nohang), or an Error

namespace detail {
extern sync::SpinLock g_lock;
extern SyscallHandler g_syscalls[kMaxSyscalls];
extern uint8_t g_clean_fpu[512];  // 16-byte aligned (fxrstor)
void init_clean_fpu();
}  // namespace detail

namespace sig {
template <typename Frame>
bool deliver(Frame* f);
extern template bool deliver<SyscallFrame>(SyscallFrame* f);
}  // namespace sig

// Scoped by the calling Linux syscall's kernel thread only. The C# backend
// completes it exactly once with the real new File and native peer data.
struct SocketInstallRequest {
    const FdRef* replace;
    const FdRef* input;
    FdRef* installed;
    uint8_t flags;
    bool used;
};

namespace sys {
vfs::File* take(uint64_t fd);
constexpr uint8_t kFdNonBlock = 1, kFdCloexec = 2;
constexpr uint8_t linux_fd_flags(uint32_t flags) {
    return uint8_t(((flags & 0x800) ? kFdNonBlock : 0) | ((flags & 0x80000) ? kFdCloexec : 0));
}
// Consumes the File reference, even on failure; optional capture holds a
// separate checked reference to the actual published slot for exact rollback.
int64_t install(vfs::File* f, uint32_t from, uint8_t flags = 0,
                Process::LinuxSocket socket = {}, FdRef* capture = nullptr);
int64_t install_pair(vfs::File* first, vfs::File* second, uint8_t flags,
                     FdRef& first_ref, FdRef& second_ref);
int64_t duplicate(uint64_t from_fd, uint32_t min_fd, uint8_t flags);
int64_t duplicate_to(uint64_t from_fd, uint64_t target, uint8_t flags);
bool fd_snapshot(const FdRef& ref, uint8_t* flags, uint32_t* dir, Process::LinuxSocket* socket);
bool fd_update_flags(const FdRef& ref, uint8_t mask, uint8_t value);
bool fd_advance_dir(const FdRef& ref, uint32_t expected);
bool fd_update_socket(const FdRef& ref, const Process::LinuxSocket& socket);
int64_t user_path(uint64_t address, char* out);
int64_t read_held_file(vfs::File* f, uint64_t buffer, uint64_t length);
int64_t write_held_file(vfs::File* f, uint64_t buffer, uint64_t length);
int64_t sys_read(uint64_t fd, uint64_t buffer, uint64_t length);
int64_t sys_write(uint64_t fd, uint64_t buffer, uint64_t length);
int64_t sys_close(uint64_t fd);
int64_t sys_seek(uint64_t fd, uint64_t offset, uint64_t whence);
int64_t sys_dup(uint64_t fd);
int64_t sys_dup2(uint64_t fd, uint64_t target);
int64_t sys_getcwd(uint64_t buffer, uint64_t capacity);
int64_t sys_truncate(uint64_t fd, uint64_t size);
int64_t sys_pipe(uint64_t out, uint8_t flags = 0);
int64_t sys_unmap(uint64_t address, uint64_t length);
int64_t sys_protect(uint64_t address, uint64_t length, uint64_t flags);
int64_t sys_futex_wait(uint64_t address, uint64_t expected, uint64_t timeout_ms);
int64_t sys_futex_wake(uint64_t address, uint64_t count);
// Caller already retains the exact File for this operation; no numeric fd relookup.
int64_t map_held_file(vfs::File* source, uint64_t length, uint64_t flags);
int64_t sys_mmap(uint64_t fd, uint64_t length, uint64_t flags);
int64_t sys_alloc(uint64_t bytes);
int64_t unmap_mapping(Process* p, uint64_t address, uint64_t length); // native length=0 whole map
}  // namespace sys

}  // namespace neko::proc

// arch/x86_64/syscall.S: enters ring 3 with every register of `frame` (a clone()d thread). Never returns.
extern "C" [[noreturn]] void neko_enter_user_frame(const neko::proc::SyscallFrame* frame);
