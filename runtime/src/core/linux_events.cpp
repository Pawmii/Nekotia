// epoll, eventfd, timerfd and memfd for the Linux layer (linux_internal.hpp). All are anonymous VFS objects.
//
//   epoll    an interest list (fd, events, data); epoll_wait polls those files like poll() does (level
//            triggered; EPOLLET is treated as level, which is correct for code that drains until EAGAIN;
//            EPOLLONESHOT disarms an entry after it fires)
//   eventfd  a 64-bit counter (EFD_SEMAPHORE reads one at a time)
//   timerfd  an expiry time and an interval on CLOCK_MONOTONIC / CLOCK_REALTIME; read gives the expirations.
//            Waits on it are bounded by its next expiry (poll_timeout_cap), since nothing wakes pollers then
//   memfd    a growable file in memory: pages appear when written or mapped, ftruncate resizes, mmap shares
#include <neko/runtime.hpp>
#include <neko/sched.hpp>

#include "linux_internal.hpp"
#include "process_internal.hpp"

namespace neko::linux::events {
namespace {

using namespace proc;

constexpr uint64_t kPage = pmm::kPageSize;

// ---------------------------------------------------------------- eventfd

struct EventFd {
    uint64_t count;
    bool semaphore;
    sync::SpinLock lock;
    sync::Semaphore changed;
    uint32_t waiting;
};

void wake(EventFd* e) {
    while (e->waiting) {
        --e->waiting;
        e->changed.signal();
    }
    vfs::notify();
}

int64_t eventfd_read(void* context, uint64_t, void* buffer, uint64_t length) {
    auto* e = static_cast<EventFd*>(context);
    if (length < 8) return kErrBadArgument;
    e->lock.lock();
    while (e->count == 0) {
        ++e->waiting;
        e->lock.unlock();
        if (!e->changed.wait_interruptible()) return kErrInterrupted;
        e->lock.lock();
    }
    uint64_t v = e->semaphore ? 1 : e->count;
    e->count -= v;
    wake(e);
    e->lock.unlock();
    mem::copy(buffer, &v, 8);
    return 8;
}

int64_t eventfd_write(void* context, uint64_t, const void* buffer, uint64_t length) {
    auto* e = static_cast<EventFd*>(context);
    if (length < 8) return kErrBadArgument;
    uint64_t v;
    mem::copy(&v, buffer, 8);
    if (v == ~0ull) return kErrBadArgument;
    sync::ScopedLock guard(e->lock);
    if (e->count + v < e->count || e->count + v == ~0ull) return kErrBusy;  // would overflow: EAGAIN
    e->count += v;
    wake(e);
    return 8;
}

uint32_t eventfd_poll(void* context, uint32_t) {
    auto* e = static_cast<EventFd*>(context);
    sync::ScopedLock guard(e->lock);
    return (e->count ? vfs::kPollIn : 0) | (e->count < ~0ull - 1 ? vfs::kPollOut : 0);
}

void eventfd_release(void* context) { heap::free(context); }

const vfs::DeviceOps kEventFdOps = {eventfd_read, eventfd_write, nullptr, nullptr, eventfd_release, nullptr, eventfd_poll,
                                    nullptr, nullptr};

// ---------------------------------------------------------------- timerfd

struct TimerFd {
    bool realtime;
    uint64_t next_ms;      // 0 = disarmed (on the clock of the timer)
    uint64_t interval_ms;
    sync::SpinLock lock;
};

uint64_t now_of(const TimerFd* t) { return t->realtime ? realtime_ms() : time::uptime_ms(); }

// Expirations since the last read (advances next_ms). lock held.
uint64_t expirations(TimerFd* t) {
    if (!t->next_ms) return 0;
    uint64_t now = now_of(t);
    if (now < t->next_ms) return 0;
    if (!t->interval_ms) {
        t->next_ms = 0;
        return 1;
    }
    uint64_t n = (now - t->next_ms) / t->interval_ms + 1;
    t->next_ms += n * t->interval_ms;
    return n;
}

int64_t timerfd_read(void* context, uint64_t, void* buffer, uint64_t length) {
    auto* t = static_cast<TimerFd*>(context);
    if (length < 8) return kErrBadArgument;
    for (;;) {
        uint64_t wait_ms;
        {
            sync::ScopedLock guard(t->lock);
            uint64_t n = expirations(t);
            if (n) {
                mem::copy(buffer, &n, 8);
                return 8;
            }
            if (!t->next_ms) return kErrBusy;  // disarmed: would block for ever (callers poll first)
            wait_ms = t->next_ms - now_of(t);
        }
        sched::sleep_ms(wait_ms ? wait_ms : 1);
        if (sched::killed()) return kErrInterrupted;
    }
}

uint32_t timerfd_poll(void* context, uint32_t) {
    auto* t = static_cast<TimerFd*>(context);
    sync::ScopedLock guard(t->lock);
    return t->next_ms && now_of(t) >= t->next_ms ? vfs::kPollIn : 0;
}

void timerfd_release(void* context) { heap::free(context); }

const vfs::DeviceOps kTimerFdOps = {timerfd_read, nullptr, nullptr, nullptr, timerfd_release, nullptr, timerfd_poll, nullptr,
                                    nullptr};

// ---------------------------------------------------------------- memfd

constexpr uint64_t kMaxMemfd = 1ull << 30;

struct Memfd {
    uint64_t size;
    uint64_t capacity;  // entries in frames
    void** frames;      // nullptr = not there yet (reads as zeros)
    sync::SpinLock lock;
};

bool grow_table(Memfd* m, uint64_t pages) {
    if (pages <= m->capacity) return true;
    uint64_t want = m->capacity ? m->capacity : 16;
    while (want < pages) want *= 2;
    auto* t = static_cast<void**>(heap::alloc_zeroed(want * sizeof(void*)));
    if (!t) return false;
    if (m->frames) mem::copy(t, m->frames, m->capacity * sizeof(void*));
    heap::free(m->frames);
    m->frames = t;
    m->capacity = want;
    return true;
}

void* frame(Memfd* m, uint64_t index) {  // lock held
    if (!m->frames[index]) {
        void* p = pmm::alloc_page();
        if (!p) return nullptr;
        mem::set(p, 0, kPage);
        m->frames[index] = p;
    }
    return m->frames[index];
}

int64_t memfd_read(void* context, uint64_t offset, void* buffer, uint64_t length) {
    auto* m = static_cast<Memfd*>(context);
    sync::ScopedLock guard(m->lock);
    if (offset >= m->size) return 0;
    if (length > m->size - offset) length = m->size - offset;
    auto* out = static_cast<uint8_t*>(buffer);
    for (uint64_t done = 0; done < length;) {
        uint64_t at = offset + done, n = kPage - at % kPage;
        if (n > length - done) n = length - done;
        void* f = m->frames[at / kPage];
        if (f) mem::copy(out + done, static_cast<uint8_t*>(f) + at % kPage, n);
        else mem::set(out + done, 0, n);
        done += n;
    }
    return int64_t(length);
}

int64_t memfd_write(void* context, uint64_t offset, const void* buffer, uint64_t length) {
    auto* m = static_cast<Memfd*>(context);
    sync::ScopedLock guard(m->lock);
    if (offset + length > kMaxMemfd || offset + length < offset) return kErrNoMemory;
    if (!grow_table(m, (offset + length + kPage - 1) / kPage)) return kErrNoMemory;
    auto* in = static_cast<const uint8_t*>(buffer);
    for (uint64_t done = 0; done < length;) {
        uint64_t at = offset + done, n = kPage - at % kPage;
        if (n > length - done) n = length - done;
        void* f = frame(m, at / kPage);
        if (!f) return done ? int64_t(done) : kErrNoMemory;
        mem::copy(static_cast<uint8_t*>(f) + at % kPage, in + done, n);
        done += n;
    }
    if (offset + length > m->size) m->size = offset + length;
    return int64_t(length);
}

uint64_t memfd_size(void* context) { return static_cast<Memfd*>(context)->size; }

int64_t memfd_map(void* context, uint64_t offset, uint64_t& phys, bool& write_combining) {
    auto* m = static_cast<Memfd*>(context);
    sync::ScopedLock guard(m->lock);
    if (offset >= mem::align_up(m->size, kPage)) return kErrBadArgument;
    void* f = frame(m, offset / kPage);
    if (!f) return kErrNoMemory;
    phys = pmm::virt_to_phys(f);
    write_combining = false;
    return 0;
}

void memfd_release(void* context) {
    auto* m = static_cast<Memfd*>(context);
    for (uint64_t i = 0; i < m->capacity; ++i)
        if (m->frames[i]) pmm::free_page(m->frames[i]);
    heap::free(m->frames);
    heap::free(m);
}

const vfs::DeviceOps kMemfdOps = {memfd_read, memfd_write, memfd_size, nullptr, memfd_release, nullptr, nullptr, memfd_map,
                                  nullptr};

// ---------------------------------------------------------------- epoll

constexpr uint32_t kMaxInterest = 128;

struct Interest {
    int32_t fd;
    uint32_t events;
    uint64_t data;
    bool armed;
};

struct Epoll {
    Interest list[kMaxInterest];
    uint32_t count;
    sync::SpinLock lock;
};

void epoll_release(void* context) { heap::free(context); }
uint32_t epoll_poll(void* context, uint32_t);
const vfs::DeviceOps kEpollOps = {nullptr, nullptr, nullptr, nullptr, epoll_release, nullptr, epoll_poll, nullptr, nullptr};

constexpr uint32_t EPOLLIN = 1, EPOLLPRI = 2, EPOLLOUT = 4, EPOLLERR = 8, EPOLLHUP = 16, EPOLLRDHUP = 0x2000,
                   EPOLLONESHOT = 1u << 30;

uint32_t wanted_of(uint32_t events) {
    return ((events & (EPOLLIN | EPOLLPRI)) ? vfs::kPollIn : 0) | ((events & EPOLLOUT) ? vfs::kPollOut : 0);
}

uint32_t epoll_poll(void* context, uint32_t) {  // an epoll fd is readable when one of its files is ready
    auto* ep = static_cast<Epoll*>(context);
    Interest list[kMaxInterest];
    uint32_t n;
    {
        sync::ScopedLock guard(ep->lock);
        n = ep->count;
        mem::copy(list, ep->list, n * sizeof(Interest));
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (!list[i].armed) continue;
        vfs::File* f = sys::take(uint64_t(list[i].fd));
        if (!f) continue;
        uint32_t r = vfs::poll(f, wanted_of(list[i].events));
        vfs::close(f);
        if (r) return vfs::kPollIn;
    }
    return 0;
}

template <typename T>
T* object(uint64_t fd, const vfs::DeviceOps* ops, FdRef& held) {
    return fd_acquire(fd, held) ? static_cast<T*>(vfs::object_context(held.file, ops)) : nullptr;
}

int64_t install(const char* name, const vfs::DeviceOps* ops, void* context, uint32_t vflags, uint32_t linux_flags) {
    vfs::File* f = vfs::open_object(name, ops, context, vflags);
    if (!f) {
        heap::free(context);
        return kErrNoMemory;
    }
    return sys::install(f, 0, sys::linux_fd_flags(linux_flags));
}

}  // namespace

int64_t eventfd(uint64_t initial, uint32_t flags) {
    auto* e = static_cast<EventFd*>(heap::alloc_zeroed(sizeof(EventFd)));
    if (!e) return kErrNoMemory;
    e->count = initial;
    e->semaphore = flags & 1;
    return install("eventfd", &kEventFdOps, e, vfs::kRead | vfs::kWrite, flags);
}

int64_t timerfd_create(int clock, uint32_t flags) {
    auto* t = static_cast<TimerFd*>(heap::alloc_zeroed(sizeof(TimerFd)));
    if (!t) return kErrNoMemory;
    t->realtime = clock == 0 || clock == 8;
    return install("timerfd", &kTimerFdOps, t, vfs::kRead, flags);
}

int64_t timerfd_settime(uint64_t fd, bool absolute, uint64_t value_ms, uint64_t interval_ms, uint64_t& old_value_ms,
                        uint64_t& old_interval_ms) {
    FdRef held;
    auto* t = object<TimerFd>(fd, &kTimerFdOps, held);
    if (!t) return kErrBadFd;
    sync::ScopedLock guard(t->lock);
    uint64_t now = now_of(t);
    old_value_ms = t->next_ms > now ? t->next_ms - now : 0;
    old_interval_ms = t->interval_ms;
    t->interval_ms = interval_ms;
    if (value_ms == 0) t->next_ms = 0;
    else t->next_ms = absolute ? value_ms : now + value_ms;
    if (absolute && t->next_ms == 0) t->next_ms = 1;
    vfs::notify();
    return 0;
}

int64_t timerfd_gettime(uint64_t fd, uint64_t& value_ms, uint64_t& interval_ms) {
    FdRef held;
    auto* t = object<TimerFd>(fd, &kTimerFdOps, held);
    if (!t) return kErrBadFd;
    sync::ScopedLock guard(t->lock);
    uint64_t now = now_of(t);
    value_ms = t->next_ms > now ? t->next_ms - now : (t->next_ms ? 1 : 0);
    interval_ms = t->interval_ms;
    return 0;
}

uint64_t poll_timeout_cap(vfs::File* f, uint64_t timeout_ms) {
    auto* t = static_cast<TimerFd*>(vfs::object_context(f, &kTimerFdOps));
    if (!t) {
        if (auto* ep = static_cast<Epoll*>(vfs::object_context(f, &kEpollOps))) {  // an epoll: its timers count too
            Interest list[kMaxInterest];
            uint32_t n;
            {
                sync::ScopedLock guard(ep->lock);
                n = ep->count;
                mem::copy(list, ep->list, n * sizeof(Interest));
            }
            for (uint32_t i = 0; i < n; ++i) {
                FdRef timer;
                auto* tt = object<TimerFd>(uint64_t(list[i].fd), &kTimerFdOps, timer);
                if (!tt) continue;
                sync::ScopedLock tg(tt->lock);
                if (!tt->next_ms) continue;
                uint64_t now = now_of(tt), left = tt->next_ms > now ? tt->next_ms - now : 0;
                if (left < timeout_ms) timeout_ms = left;
            }
        }
        return timeout_ms;
    }
    sync::ScopedLock guard(t->lock);
    if (!t->next_ms) return timeout_ms;
    uint64_t now = now_of(t), left = t->next_ms > now ? t->next_ms - now : 0;
    return left < timeout_ms ? left : timeout_ms;
}

int64_t memfd_create(uint32_t flags) {
    auto* m = static_cast<Memfd*>(heap::alloc_zeroed(sizeof(Memfd)));
    if (!m) return kErrNoMemory;
    vfs::File* f = vfs::open_object("memfd", &kMemfdOps, m, vfs::kRead | vfs::kWrite);
    if (!f) {
        heap::free(m);
        return kErrNoMemory;
    }
    return sys::install(f, 0, flags & 1 ? sys::kFdCloexec : 0); // MFD_CLOEXEC
}

bool memfd_truncate(uint64_t fd, uint64_t size, int64_t& result) {
    FdRef held;
    auto* m = object<Memfd>(fd, &kMemfdOps, held);
    if (!m) return false;
    if (size > kMaxMemfd) {
        result = kErrNoMemory;
        return true;
    }
    sync::ScopedLock guard(m->lock);
    const uint64_t pages = (size + kPage - 1) / kPage;
    if (size == m->size) { result = 0; return true; }
    if (size < m->size) {
        // Native Shared PTEs cannot yet implement Linux SIGBUS/revocation
        // after shrink. Refuse shrink while any actual File alias has a
        // mapping lease (including in-flight maps and inherited children).
        // The exclusive gate competes atomically with map/clone retain;
        // no observed count race may return a live frame to PMM.
        if (!vfs::begin_unmapped_resize(held.file)) { result = kErrBusy; return true; }
        for (uint64_t i = pages; i < m->capacity; ++i) {
            if (m->frames[i]) {
                pmm::free_page(m->frames[i]);
                m->frames[i] = nullptr;
            }
        }
        if (size % kPage && m->frames[size / kPage])
            mem::set(static_cast<uint8_t*>(m->frames[size / kPage]) + size % kPage, 0, kPage - size % kPage);
        m->size = size;
        vfs::end_unmapped_resize(held.file);
    } else {
        // Growth preserves all existing page backing; enlarging the sparse
        // pointer table never invalidates a committed Shared PTE.
        if (!grow_table(m, pages)) { result = kErrNoMemory; return true; }
        m->size = size;
    }
    result = 0;
    return true;
}

bool memfd_size_of(vfs::File* f, uint64_t& size) {
    auto* m = static_cast<Memfd*>(vfs::object_context(f, &kMemfdOps));
    if (!m) return false;
    sync::ScopedLock guard(m->lock);
    size = m->size;
    return true;
}

int64_t epoll_create(uint32_t flags) {
    auto* ep = static_cast<Epoll*>(heap::alloc_zeroed(sizeof(Epoll)));
    if (!ep) return kErrNoMemory;
    return install("epoll", &kEpollOps, ep, vfs::kRead, flags);
}

int64_t epoll_ctl(uint64_t epfd, int op, int32_t fd, uint32_t events, uint64_t data) {
    FdRef held;
    auto* ep = object<Epoll>(epfd, &kEpollOps, held);
    if (!ep) return kErrBadFd;
    FdRef target;
    if (!fd_acquire(uint64_t(fd), target)) return kErrBadFd;
    if (uint64_t(fd) == epfd) return kErrBadArgument;
    sync::ScopedLock guard(ep->lock);
    Interest* found = nullptr;
    for (uint32_t i = 0; i < ep->count; ++i)
        if (ep->list[i].fd == fd) found = &ep->list[i];
    switch (op) {
        case 1:  // EPOLL_CTL_ADD
            if (found) return kErrExists;
            if (ep->count == kMaxInterest) return kErrNoMemory;
            ep->list[ep->count++] = {fd, events, data, true};
            return 0;
        case 2:  // EPOLL_CTL_DEL
            if (!found) return kErrNotFound;
            *found = ep->list[--ep->count];
            return 0;
        case 3:  // EPOLL_CTL_MOD
            if (!found) return kErrNotFound;
            found->events = events;
            found->data = data;
            found->armed = true;
            return 0;
    }
    return kErrBadArgument;
}

int64_t epoll_wait(uint64_t epfd, EpollEvent* out, uint32_t max, uint64_t timeout_ms) {
    FdRef held;
    auto* ep = object<Epoll>(epfd, &kEpollOps, held);
    if (!ep) return kErrBadFd;
    if (max == 0) return kErrBadArgument;
    Interest list[kMaxInterest];
    uint32_t n;
    {
        sync::ScopedLock guard(ep->lock);
        n = 0;
        for (uint32_t i = 0; i < ep->count; ++i)
            if (ep->list[i].armed) list[n++] = ep->list[i];
    }
    vfs::File* files[kMaxInterest];
    uint32_t wanted[kMaxInterest], ready[kMaxInterest], index[kMaxInterest];
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; ++i) {
        vfs::File* f = sys::take(uint64_t(list[i].fd));
        if (!f) continue;  // closed meanwhile: as if removed
        timeout_ms = poll_timeout_cap(f, timeout_ms);
        files[m] = f;
        wanted[m] = wanted_of(list[i].events);
        index[m++] = i;
    }
    int64_t r = 0;
    if (m) r = vfs::poll_wait(files, wanted, ready, m, timeout_ms);
    else if (timeout_ms) {
        if (timeout_ms == ~0ull) return kErrInterrupted;
        sched::sleep_ms(timeout_ms);
    }
    uint32_t got = 0;
    for (uint32_t k = 0; k < m; ++k) {
        if (r > 0 && ready[k] && got < max) {
            const Interest& it = list[index[k]];
            uint32_t ev = 0;
            if (ready[k] & vfs::kPollIn) ev |= it.events & (EPOLLIN | EPOLLPRI);
            if (ready[k] & vfs::kPollOut) ev |= it.events & EPOLLOUT;
            if (ready[k] & vfs::kPollHup) ev |= EPOLLHUP | (it.events & (EPOLLRDHUP | EPOLLIN));
            if (ev) {
                out[got].events = ev;
                out[got].data = it.data;
                ++got;
                if (it.events & EPOLLONESHOT) {
                    sync::ScopedLock guard(ep->lock);
                    for (uint32_t i = 0; i < ep->count; ++i)
                        if (ep->list[i].fd == it.fd) ep->list[i].armed = false;
                }
            }
        }
        vfs::close(files[k]);
    }
    if (r < 0) return r;
    return got;
}

}  // namespace neko::linux::events
