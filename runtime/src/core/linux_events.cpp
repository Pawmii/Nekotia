// epoll, eventfd, timerfd and memfd for the Linux layer (linux_internal.hpp). All are anonymous VFS objects.
//
//   epoll    bounded weak registrations of actual open File descriptions + original fd keys;
//            final File close detaches them. Real device poll events, level-triggered subset
//            (EPOLLET treated as level); EPOLLONESHOT disarms only the same registration generation.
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
};

constexpr uint64_t kEventMax = ~uint64_t(0) - 1;

// Revision observation happens outside the object lock. Waiters register
// against the same native VFS notification sequence, never stale per-object
// waiting counts or semaphore credits. An actual File ref pins the object
// throughout either operation; no context can be freed while it is running.
int64_t counter_wait(uint64_t observed, uint64_t timeout_ms) {
    if (!sched::running() || exc::state()->irq_depth) return kErrNotSupported;
    {
        cpu::InterruptGuard irq;
        if (!(irq.flags & (1u << 9))) return kErrNotSupported;
    }
    if (sched::interrupt_pending(sched::current())) return kErrInterrupted;
    return vfs::wait_poll_change(observed, timeout_ms);
}

int64_t eventfd_take(EventFd* e, bool nonblock, uint64_t& value) {
    for (;;) {
        const uint64_t observed = vfs::poll_revision();
        bool taken = false;
        {
            sync::ScopedLock guard(e->lock);
            if (e->count) {
                value = e->semaphore ? 1 : e->count;
                e->count -= value;
                taken = true;
            } else if (nonblock) return kErrBusy;
        }
        if (taken) {
            vfs::notify(); // capacity really became available to writers
            return 8;
        }
        int64_t wait = counter_wait(observed, ~0ull);
        if (wait < 0) return wait;
    }
}

int64_t eventfd_add(EventFd* e, bool nonblock, uint64_t value) {
    if (value == ~0ull) return kErrBadArgument;
    for (;;) {
        const uint64_t observed = vfs::poll_revision();
        bool added = false;
        {
            sync::ScopedLock guard(e->lock);
            if (value <= kEventMax - e->count) {
                e->count += value;
                added = true;
            } else if (nonblock) return kErrBusy;
        }
        if (added) {
            if (value) vfs::notify();
            return 8;
        }
        int64_t wait = counter_wait(observed, ~0ull);
        if (wait < 0) return wait;
    }
}

int64_t eventfd_read(void* context, uint64_t, void* buffer, uint64_t length) {
    if (length < 8) return kErrBadArgument;
    uint64_t value = 0;
    int64_t r = eventfd_take(static_cast<EventFd*>(context), false, value);
    if (r == 8) mem::copy(buffer, &value, 8);
    return r;
}

int64_t eventfd_write(void* context, uint64_t, const void* buffer, uint64_t length) {
    if (length < 8) return kErrBadArgument;
    uint64_t value;
    mem::copy(&value, buffer, 8);
    return eventfd_add(static_cast<EventFd*>(context), false, value);
}

uint32_t eventfd_poll(void* context, uint32_t) {
    auto* e = static_cast<EventFd*>(context);
    sync::ScopedLock guard(e->lock);
    return (e->count ? vfs::kPollIn : 0) | (e->count < kEventMax ? vfs::kPollOut : 0);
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

// A finite deadline can be nearly UINT64_MAX in the timer's clock. The
// scheduler's semaphore wait forms uptime + relative timeout later, so
// never give it a user-sized far interval (or confuse it with the infinite
// disarmed sentinel). Actual state and deadline are rescanned on every
// notification or slice expiry; a slice never fabricates an expiration.
constexpr uint64_t kTimerWaitSliceMs = 60000;
constexpr uint64_t timer_wait_slice(uint64_t deadline, uint64_t now) {
    if (deadline <= now) return 0;
    uint64_t left = deadline - now;
    return left > kTimerWaitSliceMs ? kTimerWaitSliceMs : left;
}
static_assert(timer_wait_slice(~uint64_t(0), 0) == kTimerWaitSliceMs);
static_assert(timer_wait_slice(~uint64_t(0), ~uint64_t(0) - 1) == 1);
static_assert(timer_wait_slice(100, 100) == 0 && timer_wait_slice(101, 100) == 1);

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
    // Do not wrap an unrepresentable future periodic deadline back into
    // the past. The actual elapsed count is still returned to its reader.
    if (n > (~uint64_t(0) - t->next_ms) / t->interval_ms) t->next_ms = 0;
    else t->next_ms += n * t->interval_ms;
    return n;
}

int64_t timerfd_take(TimerFd* t, bool nonblock, uint64_t& value) {
    for (;;) {
        const uint64_t observed = vfs::poll_revision();
        uint64_t wait_ms = ~0ull;
        bool taken = false;
        {
            sync::ScopedLock guard(t->lock);
            if (uint64_t n = expirations(t)) {
                value = n;
                taken = true;
            } else if (nonblock) return kErrBusy;
            else if (t->next_ms) {
                const uint64_t now = now_of(t);
                wait_ms = timer_wait_slice(t->next_ms, now);
            }
        }
        if (taken) {
            vfs::notify(); // consumption may have changed the next real deadline
            return 8;
        }
        if (!wait_ms) continue; // the actual clock reached its deadline during the scan
        // A disarmed timer has no deadline, but is a real interruptible
        // read wait. Re-arm/disarm notifies and causes a fresh deadline
        // computation; never sleep the previously captured stale interval.
        int64_t wait = counter_wait(observed, wait_ms);
        if (wait < 0) return wait;
    }
}

int64_t timerfd_read(void* context, uint64_t, void* buffer, uint64_t length) {
    if (length < 8) return kErrBadArgument;
    uint64_t value = 0;
    int64_t r = timerfd_take(static_cast<TimerFd*>(context), false, value);
    if (r == 8) mem::copy(buffer, &value, 8);
    return r;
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
    vfs::FileWatch watch; // stable embedded weak membership; never move/copy
    uint64_t generation = 0;
    int32_t fd = -1;      // original numeric key, never relooked-up for readiness
    uint32_t events = 0;
    uint64_t data = 0;
    bool armed = false;
};

struct Epoll {
    Interest list[kMaxInterest]{};
    uint64_t next_generation = 1;
    uint32_t cursor = 0;
    sync::SpinLock lock{};
};

void epoll_release(void* context) {
    auto* ep = static_cast<Epoll*>(context);
    // Last epoll File reference: no waiter/ctl/poll holds this Epoll now.
    // The target File may independently be closing; each detach is safe
    // even after its final-close invalidation. Never close a target here.
    for (auto& it : ep->list) vfs::watch_detach(it.watch);
    ep->~Epoll();
    heap::free(ep);
}
uint32_t epoll_poll(void* context, uint32_t);
const vfs::DeviceOps kEpollOps = {nullptr, nullptr, nullptr, nullptr, epoll_release, nullptr, epoll_poll, nullptr, nullptr};

constexpr uint32_t EPOLLIN = 1, EPOLLPRI = 2, EPOLLOUT = 4, EPOLLERR = 8, EPOLLHUP = 16, EPOLLRDHUP = 0x2000,
                   EPOLLONESHOT = 1u << 30;

uint32_t wanted_of(uint32_t events) {
    return ((events & (EPOLLIN | EPOLLPRI)) ? vfs::kPollIn : 0) | ((events & EPOLLOUT) ? vfs::kPollOut : 0);
}
uint32_t events_of(uint32_t events, uint32_t ready) {
    uint32_t result = 0;
    if (ready & vfs::kPollIn) result |= events & (EPOLLIN | EPOLLPRI);
    if (ready & vfs::kPollOut) result |= events & EPOLLOUT;
    if (ready & vfs::kPollHup) result |= EPOLLHUP | (events & (EPOLLRDHUP | EPOLLIN));
    return result; // no invented EPOLLERR or device event
}

uint64_t direct_timer_cap(vfs::File* held, uint64_t timeout_ms) {
    auto* t = static_cast<TimerFd*>(vfs::object_context(held, &kTimerFdOps));
    if (!t) return timeout_ms;
    sync::ScopedLock guard(t->lock);
    if (!t->next_ms) return timeout_ms;
    // A cap limits only one wait slice. Both Linux poll and epoll
    // rescan until actual readiness or their original overall timeout.
    const uint64_t left = timer_wait_slice(t->next_ms, now_of(t));
    return left < timeout_ms ? left : timeout_ms;
}

struct Snapshot {
    vfs::File* file;
    uint64_t generation;
    uint32_t slot, events;
};

// The Epoll File is held throughout. Under ep->lock take only checked
// temporary File refs through weak watches. No target callback/close or
// sleep under either lock. All refs are released before a blocking wait.
uint32_t snapshot(Epoll* ep, Snapshot (&list)[kMaxInterest]) {
    sync::ScopedLock guard(ep->lock);
    uint32_t n = 0;
    for (uint32_t step = 0; step < kMaxInterest; ++step) {
        uint32_t i = (ep->cursor + step) % kMaxInterest;
        const auto& it = ep->list[i];
        if (!it.armed || !it.generation) continue;
        if (auto* f = vfs::watch_acquire(it.watch)) list[n++] = {f, it.generation, i, it.events};
    }
    return n;
}

uint32_t scan(Epoll* ep, EpollEvent* out, uint32_t max, uint64_t& timer_cap, bool consume) {
    Snapshot list[kMaxInterest];
    uint32_t n = snapshot(ep, list), got = 0;
    for (uint32_t k = 0; k < n; ++k) {
        const auto& item = list[k];
        const uint32_t wanted = wanted_of(item.events);
        uint32_t ev = events_of(item.events, vfs::poll(item.file, wanted));
        if (wanted & vfs::kPollIn) timer_cap = direct_timer_cap(item.file, timer_cap);
        if (ev && got < max) {
            sync::ScopedLock guard(ep->lock);
            auto& it = ep->list[item.slot];
            // DEL/MOD/reuse cannot substitute a new File, data value or
            // one-shot arm for a stale snapshot. A competing waiter must
            // also observe the actual one-shot disarm before delivery.
            if (it.armed && it.generation == item.generation && vfs::watch_matches(it.watch, item.file)) {
                if (out) { out[got].events = ev; out[got].data = it.data; }
                ++got;
                if (consume) {
                    if (it.events & EPOLLONESHOT) it.armed = false;
                    ep->cursor = (item.slot + 1) % kMaxInterest;
                }
            }
        }
        vfs::close(item.file);
    }
    return got;
}

uint32_t epoll_poll(void* context, uint32_t) {
    uint64_t timer_cap = ~0ull;
    return scan(static_cast<Epoll*>(context), nullptr, 1, timer_cap, false) ? vfs::kPollIn : 0;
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
    e->count = uint32_t(initial); // Linux eventfd(2) initial argument is unsigned int
    e->semaphore = flags & 1;
    return install("eventfd", &kEventFdOps, e, vfs::kRead | vfs::kWrite, flags);
}

bool counter_read(vfs::File* held, bool nonblock, uint64_t user, uint64_t length, int64_t& result) {
    auto* event = static_cast<EventFd*>(vfs::object_context(held, &kEventFdOps));
    auto* timer = static_cast<TimerFd*>(vfs::object_context(held, &kTimerFdOps));
    if (!event && !timer) return false;
    if (!(vfs::flags(held) & vfs::kRead)) { result = kErrAccess; return true; }
    if (length < sizeof(uint64_t)) { result = kErrBadArgument; return true; }
    void* output = reinterpret_cast<void*>(user);
    if (!check_write(output, sizeof(uint64_t))) { result = kErrBadAddress; return true; }
    uint64_t value = 0;
    result = event ? eventfd_take(event, nonblock, value) : timerfd_take(timer, nonblock, value);
    // A real copy failure after consumption is an ordinary read error, not
    // a fabricated duplicate expiration/token or a transferable authority.
    if (result == 8 && !copy_to_user(output, &value, sizeof(value))) result = kErrBadAddress;
    return true;
}

bool counter_write(vfs::File* held, bool nonblock, uint64_t user, uint64_t length, int64_t& result) {
    auto* event = static_cast<EventFd*>(vfs::object_context(held, &kEventFdOps));
    auto* timer = static_cast<TimerFd*>(vfs::object_context(held, &kTimerFdOps));
    if (!event && !timer) return false;
    if (!event || !(vfs::flags(held) & vfs::kWrite)) { result = kErrAccess; return true; }
    if (length < sizeof(uint64_t)) { result = kErrBadArgument; return true; }
    uint64_t value;
    if (!copy_from_user(&value, reinterpret_cast<const void*>(user), sizeof(value))) {
        result = kErrBadAddress;
        return true;
    }
    result = eventfd_add(event, nonblock, value);
    return true;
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
    {
        sync::ScopedLock guard(t->lock);
        uint64_t now = now_of(t);
        if (!absolute && value_ms > ~uint64_t(0) - now) return kErrBadArgument;
        old_value_ms = t->next_ms > now ? t->next_ms - now : 0;
        old_interval_ms = t->interval_ms;
        t->interval_ms = interval_ms;
        t->next_ms = !value_ms ? 0 : absolute ? value_ms : now + value_ms;
    }
    vfs::notify(); // rearm/disarm wakes actual blocked readers and pollers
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
    // poll(epollfd) observes the same actual registered timer descriptions,
    // not any numeric descriptor in the process currently polling it.
    if (auto* ep = static_cast<Epoll*>(vfs::object_context(f, &kEpollOps))) {
        Snapshot list[kMaxInterest];
        uint32_t n = snapshot(ep, list);
        for (uint32_t i = 0; i < n; ++i) {
            if (wanted_of(list[i].events) & vfs::kPollIn)
                timeout_ms = direct_timer_cap(list[i].file, timeout_ms);
            vfs::close(list[i].file);
        }
        return timeout_ms;
    }
    return direct_timer_cap(f, timeout_ms);
}

int64_t memfd_create_object(vfs::File*& out) {
    out = nullptr;
    auto* m = static_cast<Memfd*>(heap::alloc_zeroed(sizeof(Memfd)));
    if (!m) return kErrNoMemory;
    out = vfs::open_object("memfd", &kMemfdOps, m, vfs::kRead | vfs::kWrite);
    if (!out) {
        heap::free(m);
        return kErrNoMemory;
    }
    return 0;
}

int64_t memfd_create(uint32_t flags) {
    vfs::File* f = nullptr;
    const int64_t result = memfd_create_object(f);
    if (result < 0) return result;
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
    void* storage = heap::alloc(sizeof(Epoll));
    if (!storage) return kErrNoMemory;
    auto* ep = new (storage) Epoll{};
    vfs::File* file = vfs::open_object("epoll", &kEpollOps, ep, vfs::kRead);
    if (!file) { ep->~Epoll(); heap::free(ep); return kErrNoMemory; }
    return sys::install(file, 0, sys::linux_fd_flags(flags));
}

int64_t epoll_ctl(uint64_t epfd, int op, int32_t fd, uint32_t events, uint64_t data) {
    FdRef held, target;
    auto* ep = object<Epoll>(epfd, &kEpollOps, held);
    if (!ep || !fd_acquire(uint64_t(fd), target)) return kErrBadFd;
    if (held.file == target.file) return kErrBadArgument; // including dup alias to same epoll
    // The native single-level subset has no epoll graph/cycle machinery.
    // Ordinary event registration requires a real device poll callback;
    // never inherit a nonpollable File's default byte-stream readiness.
    if (vfs::object_context(target.file, &kEpollOps) || !vfs::supports_poll_events(target.file))
        return kErrNotSupported;
    int64_t result = kErrBadArgument;
    {
        sync::ScopedLock guard(ep->lock);
        Interest *found = nullptr, *vacant = nullptr;
        for (auto& it : ep->list) {
            if (it.fd == fd && vfs::watch_matches(it.watch, target.file)) found = &it;
            else if (!vacant && !vfs::watch_attached(it.watch)) vacant = &it;
        }
        switch (op) {
            case 1: // EPOLL_CTL_ADD: key is numeric fd + open File description
                if (found) { result = kErrExists; break; }
                if (!vacant || !ep->next_generation || ep->next_generation == ~0ull) { result = kErrLimit; break; }
                result = vfs::watch_attach(target.file, vacant->watch);
                if (!result) {
                    vacant->fd = fd;
                    vacant->generation = ep->next_generation++;
                    vacant->events = events;
                    vacant->data = data;
                    vacant->armed = true;
                }
                break;
            case 2: // EPOLL_CTL_DEL: never delete a closed/reused numeric target
                if (!found) { result = kErrNotFound; break; }
                vfs::watch_detach(found->watch);
                found->fd = -1;
                found->generation = 0;
                found->events = 0;
                found->data = 0;
                found->armed = false;
                result = 0;
                break;
            case 3: // EPOLL_CTL_MOD: a new generation invalidates old snapshots
                if (!found) { result = kErrNotFound; break; }
                if (!ep->next_generation || ep->next_generation == ~0ull) { result = kErrLimit; break; }
                found->generation = ep->next_generation++;
                found->events = events;
                found->data = data;
                found->armed = true;
                result = 0;
                break;
        }
    }
    if (!result) vfs::notify(); // empty or changing waiters must rescan current membership
    return result;
}

int64_t epoll_wait(uint64_t epfd, EpollEvent* out, uint32_t max, uint64_t timeout_ms) {
    FdRef held;
    auto* ep = object<Epoll>(epfd, &kEpollOps, held);
    if (!ep) return kErrBadFd;
    if (!out || !max) return kErrBadArgument;
    const bool infinite = timeout_ms == ~0ull;
    const uint64_t start = time::uptime_ms();
    const uint64_t until = timeout_ms > ~0ull - start ? ~0ull : start + timeout_ms;
    for (;;) {
        // Observe notification revision before taking any membership
        // snapshot. ADD/MOD/DEL, actual device wake, or target final-close
        // after this point changes it and cannot be lost before sleeping.
        uint64_t observed = vfs::poll_revision();
        uint64_t now = time::uptime_ms();
        uint64_t remaining = infinite ? ~0ull : now < until ? until - now : 0;
        uint64_t cap = remaining;
        uint32_t got = scan(ep, out, max, cap, true);
        if (got) return got;
        if (sched::interrupt_pending(sched::current())) return kErrInterrupted;
        now = time::uptime_ms();
        if (!infinite && now >= until) return 0;
        if (!infinite && until - now < cap) cap = until - now;
        if (!cap) continue; // actual timer is due; re-evaluate readiness
        if (cap != ~0ull && cap > kTimerWaitSliceMs) cap = kTimerWaitSliceMs;
        // scan released ALL target refs. Watching a File cannot keep its
        // endpoint alive or prevent the real last close while we sleep.
        int64_t changed = vfs::wait_poll_change(observed, cap);
        if (changed < 0) return changed;
        // A device timer expiry or a membership/notify change both require
        // a fresh scan with the original absolute timeout.
    }
}

}  // namespace neko::linux::events
