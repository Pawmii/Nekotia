// Inside the Linux layer (core/linux*.cpp; not a public interface).
#pragma once

#include <neko/types.hpp>

namespace neko::vfs {
struct File;
}

namespace neko::proc { struct FdRef; struct FdReservation; }

namespace neko::linux {

uint64_t realtime_ms();  // CLOCK_REALTIME in ms (the RTC at boot + the timer)

namespace unix {
constexpr uint32_t kMaxName = 108;             // sun_path
constexpr uint32_t kMaxFilesPerMessage = 32;   // SCM_RIGHTS per message

bool is_unix(uint64_t fd);
int64_t create(int type, uint32_t flags);                 // the fd
int64_t pair(int type, uint32_t flags, proc::FdReservation& reserved); // unpublished socketpair
int64_t bind(uint64_t fd, const char* name, uint32_t length);
int64_t listen(uint64_t fd);
int64_t connect(uint64_t fd, const char* name, uint32_t length, bool block);
int64_t accept(uint64_t fd, uint32_t flags, bool block, proc::FdReservation& accepted);
int64_t shutdown(uint64_t fd, int how);
int64_t send_message(uint64_t fd, const uint8_t* data, uint64_t length, const int32_t* fds, uint32_t nfds, bool block);
int64_t receive_message(uint64_t fd, uint8_t* data, uint64_t length, proc::FdReservation* reserved,
                        uint32_t capacity, uint32_t fd_flags, bool block, bool peek, bool& control_truncated);
bool peer_credentials(uint64_t fd, uint32_t& pid);
bool name_of(uint64_t fd, bool peer, char* out, uint32_t& length);
}  // namespace unix

namespace events {
struct __attribute__((packed)) EpollEvent {
    uint32_t events;
    uint64_t data;
};
int64_t eventfd(uint64_t initial, uint32_t flags);
// Typed operations on the calling layer's already-retained actual File.
// Return false for non-counter objects; otherwise native result, requiring
// the exact observed nonblocking flag and atomic counter admission. No fd
// number lookup, synthesized readiness, or device event grant.
bool counter_read(vfs::File* held, bool nonblock, uint64_t user, uint64_t length, int64_t& result);
bool counter_write(vfs::File* held, bool nonblock, uint64_t user, uint64_t length, int64_t& result);
int64_t timerfd_create(int clock, uint32_t flags);
int64_t timerfd_settime(uint64_t fd, bool absolute, uint64_t value_ms, uint64_t interval_ms, uint64_t& old_value_ms,
                        uint64_t& old_interval_ms);
int64_t timerfd_gettime(uint64_t fd, uint64_t& value_ms, uint64_t& interval_ms);
// Actual held File and current timer state; cap one wait slice, never the caller's overall timeout.
uint64_t poll_timeout_cap(vfs::File* f, uint64_t timeout_ms);
// Same actual anonymous ordinary memfd allocation as memfd_create, without
// publishing an FD. Caller owns the returned File ref; no new user syscall.
int64_t memfd_create_object(vfs::File*& out);
int64_t memfd_create(uint32_t flags);
bool memfd_truncate(uint64_t fd, uint64_t size, int64_t& result);  // false: not a memfd
bool memfd_size_of(vfs::File* f, uint64_t& size);
int64_t epoll_create(uint32_t flags);
int64_t epoll_ctl(uint64_t epfd, int op, int32_t fd, uint32_t events, uint64_t data);
int64_t epoll_wait(uint64_t epfd, EpollEvent* out, uint32_t max, uint64_t timeout_ms);
}  // namespace events

}  // namespace neko::linux
