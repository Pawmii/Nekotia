// What core/linux.cpp shares with core/process.cpp (not a public interface).
#pragma once

#include <neko/process.hpp>
#include <neko/vfs.hpp>

namespace neko::proc {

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

namespace sys {
vfs::File* take(uint64_t fd);
int64_t install(vfs::File* f, uint32_t from);
int64_t user_path(uint64_t address, char* out);
int64_t sys_read(uint64_t fd, uint64_t buffer, uint64_t length);
int64_t sys_write(uint64_t fd, uint64_t buffer, uint64_t length);
int64_t sys_close(uint64_t fd);
int64_t sys_seek(uint64_t fd, uint64_t offset, uint64_t whence);
int64_t sys_dup(uint64_t fd);
int64_t sys_dup2(uint64_t fd, uint64_t target);
int64_t sys_getcwd(uint64_t buffer, uint64_t capacity);
int64_t sys_truncate(uint64_t fd, uint64_t size);
int64_t sys_pipe(uint64_t out);
int64_t sys_unmap(uint64_t address, uint64_t length);
int64_t sys_protect(uint64_t address, uint64_t length, uint64_t flags);
int64_t sys_futex_wait(uint64_t address, uint64_t expected, uint64_t timeout_ms);
int64_t sys_futex_wake(uint64_t address, uint64_t count);
int64_t sys_mmap(uint64_t fd, uint64_t length, uint64_t flags);
int64_t sys_alloc(uint64_t bytes);
int64_t unmap_mapping(Process* p, uint64_t address);
}  // namespace sys

}  // namespace neko::proc

// arch/x86_64/syscall.S: enters ring 3 with every register of `frame` (a clone()d thread). Never returns.
extern "C" [[noreturn]] void neko_enter_user_frame(const neko::proc::SyscallFrame* frame);
