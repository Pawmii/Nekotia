// The Linux compatibility layer (core/linux.cpp): static x86_64 Linux programs (musl or glibc, no dynamic
// loader) run unmodified. A program without Nekotia's ELF note gets the Linux start (argc/argv/envp/auxv on
// the stack, a brk heap) and its system calls go through the Linux numbers and structures, translated onto
// the VFS, the memory calls, futexes, sockets (kernel/Net) and the scheduler. See docs/LINUX.md.
#pragma once

#include <neko/types.hpp>

namespace neko::proc {
struct SyscallFrame;
}
namespace neko::crash {
struct CpuState;
}

namespace neko::linux {

// A system call of a Linux process; the return value is neko_syscall_dispatch's (1 = return with iretq).
uint64_t dispatch(proc::SyscallFrame* f);

// Random bytes (getrandom, /dev/urandom, AT_RANDOM): ChaCha20 keyed from RDRAND when the CPU has it, else
// from TSC jitter, re-keyed as it goes.
void random_bytes(void* out, uint64_t length);

// Signal `sig` reaches a Linux program that has a handler: the Linux signal frame (ucontext, siginfo, FPU
// state) goes on its stack and the frame returns into the handler. False when it cannot be written (the
// caller then ends the process). The FPU image is the 512 bytes below the frame (syscall.S, isr.S).
bool deliver(proc::SyscallFrame* f, uint32_t sig);
bool deliver(crash::CpuState* f, uint32_t sig);

// A thread of a Linux process ends: its clear_tid word is zeroed and woken (pthread_join waits on it).
void thread_exiting();

}  // namespace neko::linux

namespace neko::proc::detail {
uint64_t linux_random64();
}
