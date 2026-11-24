// Inside the Linux layer (core/linux*.cpp; not a public interface).
#pragma once

#include <neko/types.hpp>

namespace neko::linux {

void set_fd_flags(int64_t fd, uint32_t flags);  // Linux SOCK_NONBLOCK / SOCK_CLOEXEC (= O_NONBLOCK / O_CLOEXEC)

namespace unix {
constexpr uint32_t kMaxName = 108;             // sun_path
constexpr uint32_t kMaxFilesPerMessage = 32;   // SCM_RIGHTS per message

bool is_unix(uint64_t fd);
int64_t create(int type, uint32_t flags);                 // the fd
int64_t pair(int type, uint32_t flags, int32_t fds[2]);   // socketpair
int64_t bind(uint64_t fd, const char* name, uint32_t length);
int64_t listen(uint64_t fd);
int64_t connect(uint64_t fd, const char* name, uint32_t length, bool block);
int64_t accept(uint64_t fd, uint32_t flags, bool block);
int64_t shutdown(uint64_t fd, int how);
int64_t send_message(uint64_t fd, const uint8_t* data, uint64_t length, const int32_t* fds, uint32_t nfds, bool block);
int64_t receive_message(uint64_t fd, uint8_t* data, uint64_t length, int32_t* fds, uint32_t& nfds, uint32_t capacity,
                        uint32_t fd_flags, bool block, bool peek);
bool peer_credentials(uint64_t fd, uint32_t& pid);
bool name_of(uint64_t fd, bool peer, char* out, uint32_t& length);
}  // namespace unix

}  // namespace neko::linux
