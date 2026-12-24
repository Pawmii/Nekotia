// AF_UNIX sockets for the Linux layer (linux_internal.hpp): stream, seqpacket and datagram sockets between
// processes, socketpair, names (a path or the abstract namespace), and passing open files (SCM_RIGHTS).
//
// An end is an anonymous VFS object; a connection is two ends pointing at each other. What one end writes
// lands in the other end's 256 KiB ring. Message types keep a queue of record lengths so a read never
// spans two records. Passed files are held (with a reference) in the receiving end, tagged with the byte
// position of the message they came with; the recvmsg that starts at that byte gets them, and a read never
// runs past the next tagged byte, so files always arrive with their own message.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>

#include "linux_internal.hpp"
#include "process_internal.hpp"

namespace neko::linux::unix {
namespace {

using namespace proc;

constexpr uint32_t kRing = 256 * 1024;
constexpr uint32_t kMaxRecords = 256;
constexpr uint32_t kMaxPassed = 64;
constexpr uint32_t kBacklog = 32;
constexpr uint32_t kMaxNames = 64;

struct Passed {
    uint64_t at;     // byte position (in the receiver's stream) of the message they belong to
    uint32_t count;
    vfs::File* files[kMaxFilesPerMessage];
};

struct End {
    uint32_t refs;          // the VFS object, a peer pointer, a backlog slot
    int type;               // 1 stream, 2 datagram, 5 seqpacket
    End* peer;
    bool listening, closed, shut_write, peer_gone, bound;
    char name[kMaxName];
    uint32_t name_length;
    uint32_t owner_pid;
    // what was written to this end (by the peer)
    uint8_t* ring;
    uint64_t read_pos, write_pos;  // monotonic byte counters
    uint32_t records[kMaxRecords];
    uint32_t record_head, record_count;
    Passed passed[kMaxPassed];
    uint32_t passed_head, passed_count;
    // a listener's connections waiting for accept
    End* backlog[kBacklog];
    uint32_t backlog_head, backlog_count;
    sync::Semaphore changed;  // anything above changed: readers, writers, acceptors look again
    uint32_t waiting;
};

sync::SpinLock g_lock;
End* g_names[kMaxNames];

void wake(End* e) {
    while (e->waiting) {
        --e->waiting;
        e->changed.signal();
    }
    vfs::notify();
}

void free_end(End* e);

// Hold the actual End while releasing the global lock to sleep. A peer
// or named listener may close during a wait even though the caller holds
// its own File. If this was the last End reference, drop it outside g_lock
// and return false; callers must then not reuse the old endpoint pointer.
bool wait(End* e) {
    if (!e->refs || e->refs == UINT32_MAX || e->waiting == UINT32_MAX) return false;
    ++e->refs;
    ++e->waiting;
    g_lock.unlock();
    bool ok = e->changed.wait_interruptible();
    g_lock.lock();
    if (--e->refs == 0) {
        g_lock.unlock();
        free_end(e);
        g_lock.lock();
        return false;
    }
    return ok;
}

End* new_end(int type) {
    auto* e = static_cast<End*>(heap::alloc_zeroed(sizeof(End)));
    if (!e) return nullptr;
    e->ring = static_cast<uint8_t*>(heap::alloc(kRing));
    if (!e->ring) {
        heap::free(e);
        return nullptr;
    }
    e->type = type;
    e->refs = 1;
    e->owner_pid = proc::current_pid();
    return e;
}

void drop_passed(Passed& p) {
    for (uint32_t i = 0; i < p.count; ++i) vfs::close(p.files[i]);
    p.count = 0;
}

// g_lock held; frees when the last reference goes (files still queued are closed outside the lock by the caller).
bool unref_locked(End* e) { return --e->refs == 0; }

void free_end(End* e) {
    for (uint32_t i = 0; i < e->passed_count; ++i) drop_passed(e->passed[(e->passed_head + i) % kMaxPassed]);
    heap::free(e->ring);
    heap::free(e);
}

// ---- the VFS object

int64_t end_read(void* context, uint64_t, void* buffer, uint64_t length);
int64_t end_write(void* context, uint64_t, const void* buffer, uint64_t length);
uint32_t end_poll(void* context, uint32_t);

void end_release(void* context) {
    auto* e = static_cast<End*>(context);
    End* to_free[kBacklog + 3] = {};
    uint32_t n = 0;
    {
        sync::ScopedLock guard(g_lock);
        e->closed = true;
        wake(e); // retained peer/name waiters must observe this endpoint's close
        if (e->bound)
            for (End*& slot : g_names)
                if (slot == e) slot = nullptr;
        for (uint32_t i = 0; i < e->backlog_count; ++i) {  // connections nobody accepted: their clients see EOF
            End* s = e->backlog[(e->backlog_head + i) % kBacklog];
            s->closed = true;
            if (s->peer) {
                s->peer->peer_gone = true;
                wake(s->peer);
            }
            if (unref_locked(s)) to_free[n++] = s;
        }
        e->backlog_count = 0;
        if (e->type == 2 && e->peer && e->peer->peer != e) {  // unilateral datagram destination
            if (unref_locked(e->peer)) to_free[n++] = e->peer;
            e->peer = nullptr;
        }
        if (End* p = e->peer) {
            p->peer_gone = true;
            p->peer = nullptr;
            wake(p);
            e->peer = nullptr;
            if (unref_locked(p)) to_free[n++] = p;  // e's pointer to p
            if (unref_locked(e)) to_free[n++] = e;  // p's pointer to e
        }
        if (unref_locked(e)) to_free[n++] = e;
    }
    for (uint32_t i = 0; i < n; ++i) free_end(to_free[i]);
}

const vfs::DeviceOps kOps = {end_read, end_write, nullptr, nullptr, end_release, nullptr, end_poll, nullptr, nullptr};

uint32_t used(End* e) { return uint32_t(e->write_pos - e->read_pos); }

uint32_t end_poll(void* context, uint32_t) {
    auto* e = static_cast<End*>(context);
    sync::ScopedLock guard(g_lock);
    uint32_t r = 0;
    if (e->listening) return e->backlog_count ? vfs::kPollIn : 0;
    if (used(e) || e->peer_gone || e->shut_write) r |= vfs::kPollIn;
    if (e->peer && !e->peer_gone && kRing - used(e->peer) >= 4096) r |= vfs::kPollOut;
    if (e->peer_gone) r |= vfs::kPollHup;
    return r;
}

// Bytes the next read may take from `e`, not crossing a record or the next passed files. g_lock held.
uint32_t readable(End* e, uint64_t want) {
    uint64_t n = used(e);
    if (e->type != 1 && e->record_count) n = e->records[e->record_head];
    for (uint32_t i = 0; i < e->passed_count; ++i) {
        uint64_t at = e->passed[(e->passed_head + i) % kMaxPassed].at;
        if (at > e->read_pos && at - e->read_pos < n) n = at - e->read_pos;
    }
    return uint32_t(n < want ? n : want);
}

// Reads into kernel memory; `files` (when not null) gets the files of the message the read starts at.
int64_t receive(End* e, uint8_t* out, uint64_t length, bool block, Passed* files, bool peek,
                bool* peek_passed = nullptr) {
    if (files) files->count = 0;
    if (peek_passed) *peek_passed = false;
    if (!length) return 0; // no wait or attached-File dequeue on a zero-byte read
    // Direct ordinary VFS read discards ancillary Files. Detach under the
    // UNIX lock, but let their last-close callbacks run after unlocking.
    struct DeferredDrop {
        Passed value{};
        ~DeferredDrop() { drop_passed(value); }
    } detached;
    sync::ScopedLock guard(g_lock);
    for (;;) {
        if (used(e)) break;
        bool stream = e->type != 2;
        if (stream && (e->peer_gone || e->shut_write || (!e->peer && !e->listening))) return 0;  // end of stream
        if (!block) return kErrBusy;
        if (!wait(e)) return kErrInterrupted;
    }
    if (e->passed_count) {
        Passed& p = e->passed[e->passed_head];
        if (p.at == e->read_pos) {
            if (peek) {
                // This bounded native subset never installs FDs on peek;
                // report omitted control while leaving the real queue intact.
                if (peek_passed) *peek_passed = p.count != 0;
            } else {
                if (files) *files = p;
                else detached.value = p;
                p.count = 0;
                e->passed_head = (e->passed_head + 1) % kMaxPassed;
                --e->passed_count;
            }
        }
    }
    uint32_t record = e->type != 1 && e->record_count ? e->records[e->record_head] : 0;
    uint32_t n = readable(e, length);
    for (uint32_t i = 0; i < n; ++i) out[i] = e->ring[(e->read_pos + i) % kRing];
    if (peek) return n;
    if (e->type != 1 && e->record_count) {  // a record is consumed whole; the rest of it is dropped
        e->read_pos += record;
        e->record_head = (e->record_head + 1) % kMaxRecords;
        --e->record_count;
    } else {
        e->read_pos += n;
    }
    wake(e);
    if (e->peer) wake(e->peer);
    return n;
}

// Writes to the peer of `e`; `files` go along with this message.
int64_t send(End* e, const uint8_t* data, uint64_t length, bool block, Passed* files) {
    if (!length) {
        if (files && files->count) return kErrBadArgument;
        // A stream zero-write is no operation. Zero-byte records in this
        // native record transport cannot be represented by its byte-ring
        // readiness contract; don't wait or pretend delivery to the peer.
        return e->type == 1 ? 0 : kErrNotSupported;
    }
    sync::ScopedLock guard(g_lock);
    if (e->type != 1 && length > kRing / 2) return kErrBadArgument;  // EMSGSIZE
    uint64_t done = 0;
    bool first = true;
    while (done < length || first) {
        End* p = e->peer;
        if (!p || e->peer_gone || p->closed) return done ? int64_t(done) : kErrBrokenPipe;
        if (e->shut_write) return kErrBrokenPipe;
        uint32_t room = kRing - used(p);
        uint64_t need = e->type != 1 ? length : 1;  // records go in whole
        bool fits = room >= need && (e->type == 1 || p->record_count < kMaxRecords) &&
                    (!files || !files->count || p->passed_count < kMaxPassed);
        if (!fits) {
            if (!block) return done ? int64_t(done) : kErrBusy;
            if (!wait(p)) return done ? int64_t(done) :
                (!e->peer || e->peer_gone ? kErrBrokenPipe : kErrInterrupted);
            continue;
        }
        if (first && files && files->count) {
            files->at = p->write_pos;
            p->passed[(p->passed_head + p->passed_count) % kMaxPassed] = *files;
            ++p->passed_count;
            files->count = 0;
        }
        uint64_t n = e->type != 1 ? length : (length - done < room ? length - done : room);
        for (uint64_t i = 0; i < n; ++i) p->ring[(p->write_pos + i) % kRing] = data[done + i];
        p->write_pos += n;
        if (e->type != 1) {
            p->records[(p->record_head + p->record_count) % kMaxRecords] = uint32_t(n);
            ++p->record_count;
        }
        done += n;
        first = false;
        wake(p);
        if (length == 0) break;
    }
    return int64_t(done);
}

int64_t end_read(void* context, uint64_t, void* buffer, uint64_t length) {
    return receive(static_cast<End*>(context), static_cast<uint8_t*>(buffer), length, true, nullptr, false);
}
int64_t end_write(void* context, uint64_t, const void* buffer, uint64_t length) {
    return send(static_cast<End*>(context), static_cast<const uint8_t*>(buffer), length, true, nullptr);
}

End* end_of(uint64_t fd, FdRef& held) {
    return fd_acquire(fd, held) ? static_cast<End*>(vfs::object_context(held.file, &kOps)) : nullptr;
}

vfs::File* open_end(End* e) {
    return vfs::open_object("unix-socket", &kOps, e, vfs::kRead | vfs::kWrite);
}

bool same_name(End* e, const char* name, uint32_t length) {
    return e->name_length == length && mem::compare(e->name, name, length) == 0;
}

}  // namespace

bool is_unix(uint64_t fd) { FdRef held; return end_of(fd, held) != nullptr; }

int64_t create(int type, uint32_t flags) {
    End* e = new_end(type);
    if (!e) return kErrNoMemory;
    vfs::File* f = open_end(e);
    if (!f) { free_end(e); return kErrNoMemory; }
    // If install fails, the File's release owns cleanup, not the caller.
    return sys::install(f, 0, sys::linux_fd_flags(flags));
}

int64_t pair(int type, uint32_t flags, FdReservation& reserved) {
    End* a = new_end(type);
    End* b = new_end(type);
    if (!a || !b) {
        if (a) free_end(a);
        if (b) free_end(b);
        return kErrNoMemory;
    }
    vfs::File* fa = open_end(a);
    if (!fa) { free_end(a); free_end(b); return kErrNoMemory; }
    vfs::File* fb = open_end(b);
    if (!fb) { vfs::close(fa); free_end(b); return kErrNoMemory; }
    a->peer = b, b->peer = a;
    a->refs = b->refs = 2; // both actual File objects and mutual peer references
    vfs::File* files[] = {fa, fb};
    int64_t r = reserved.reserve(files, 2, sys::linux_fd_flags(flags));
    return r < 0 ? r : 0;
}

int64_t bind(uint64_t fd, const char* name, uint32_t length) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    if (length == 0 || length > kMaxName) return kErrBadArgument;
    sync::ScopedLock guard(g_lock);
    if (e->bound) return kErrBadArgument;
    for (End* n : g_names)
        if (n && same_name(n, name, length)) return kErrExists;  // EADDRINUSE
    for (End*& slot : g_names) {
        if (slot) continue;
        slot = e;
        mem::copy(e->name, name, length);
        e->name_length = length;
        e->bound = true;
        return 0;
    }
    return kErrLimit;
}

int64_t listen(uint64_t fd) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    if (e->type == 2) return kErrNotSupported;
    sync::ScopedLock guard(g_lock);
    e->listening = true;
    return 0;
}

int64_t connect(uint64_t fd, const char* name, uint32_t length, bool block) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    End* server = new_end(e->type);
    if (!server) return kErrNoMemory;
    sync::ScopedLock guard(g_lock);
    End* listener = nullptr;
    for (End* n : g_names)
        if (n && same_name(n, name, length)) listener = n;
    if (!listener || listener->closed) {
        free_end(server);
        return kErrNotFound;  // ECONNREFUSED / ENOENT
    }
    if (e->type == 2) {  // datagram "connect": the default destination
        free_end(server);
        if (e->peer) unref_locked(e->peer);
        e->peer = listener;
        ++listener->refs;
        return 0;
    }
    if (!listener->listening || listener->type != e->type) {
        free_end(server);
        return kErrNotFound;
    }
    if (e->peer) {
        free_end(server);
        return kErrBusy;  // EISCONN
    }
    while (listener->backlog_count == kBacklog) {
        if (!block) {
            free_end(server);
            return kErrBusy;
        }
        if (!wait(listener)) {
            free_end(server);
            return kErrInterrupted;
        }
        // The wait keeps listener alive while unlocked; after relock it
        // may have closed (and the name may now identify a different End).
        if (listener->closed || !listener->listening) {
            free_end(server);
            return kErrNotFound;
        }
        if (e->peer) {
            free_end(server);
            return kErrBusy; // another actual operation on this End connected it
        }
    }
    e->peer = server, server->peer = e;
    ++e->refs;               // server's pointer to e
    server->refs = 2;        // e's pointer + the backlog slot (becomes the object on accept)
    server->owner_pid = listener->owner_pid;
    mem::copy(server->name, listener->name, listener->name_length);
    server->name_length = listener->name_length;
    listener->backlog[(listener->backlog_head + listener->backlog_count) % kBacklog] = server;
    ++listener->backlog_count;
    wake(listener);
    return 0;
}

int64_t accept(uint64_t fd, uint32_t flags, bool block, FdReservation& accepted) {
    FdRef held;
    End* l = end_of(fd, held);
    if (!l) return kErrBadFd;
    End* s;
    {
        sync::ScopedLock guard(g_lock);
        if (!l->listening) return kErrBadArgument;
        while (!l->backlog_count) {
            if (!block) return kErrBusy;
            if (!wait(l)) return kErrInterrupted;
        }
        s = l->backlog[l->backlog_head];
        l->backlog_head = (l->backlog_head + 1) % kBacklog;
        --l->backlog_count;
        wake(l);
    }
    vfs::File* f = vfs::open_object("unix-socket", &kOps, s, vfs::kRead | vfs::kWrite);  // takes the backlog's reference
    if (!f) {
        // Transfer from backlog was already committed, but open_object
        // failure does not own/release the End. Drop that real reference.
        end_release(s);
        return kErrNoMemory;
    }
    int64_t r = accepted.reserve(&f, 1, sys::linux_fd_flags(flags));
    return r < 0 ? r : accepted.fd(0);
}

int64_t shutdown(uint64_t fd, int how) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    sync::ScopedLock guard(g_lock);
    if (how >= 1) {  // no more writing: the peer reads to the end
        e->shut_write = true;
        if (e->peer) {
            e->peer->peer_gone = true;
            wake(e->peer);
        }
    }
    return 0;
}

int64_t send_message(uint64_t fd, const uint8_t* data, uint64_t length, const int32_t* fds, uint32_t nfds, bool block) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    if (nfds > kMaxFilesPerMessage || (nfds && (!length || !fds))) return kErrBadArgument;
    Passed files{};
    // Collect real checked references from one slot-table snapshot, never
    // queue a numeric fd or partially initialized ancillary field.
    if (!sys::take_many(fds, files.files, nfds)) return kErrBadFd;
    files.count = nfds;
    int64_t r = send(e, data, length, block, &files);
    if (files.count) drop_passed(files);  // not sent (error): give the references back
    return r;
}

int64_t receive_message(uint64_t fd, uint8_t* data, uint64_t length, FdReservation* reserved,
                        uint32_t capacity, uint32_t fd_flags, bool block, bool peek, bool& control_truncated) {
    control_truncated = false;
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return kErrBadFd;
    if (capacity > kMaxFilesPerMessage || (reserved && reserved->size())) return kErrBadArgument;
    if (!length) return 0; // zero receive must not dequeue attached Files
    Passed files{};
    int64_t r = receive(e, data, length, block, &files, peek, &control_truncated);
    if (r < 0) {
        drop_passed(files);
        return r;
    }
    const uint32_t count = files.count;
    const uint32_t offered = !peek && reserved ? (capacity < count ? capacity : count) : 0;
    uint32_t retained = 0;
    if (offered) {
        // Consumes the prefix on every outcome. A short/full fd table may
        // truncate ordinary SCM_RIGHTS but cannot silently publish extras.
        int64_t n = reserved->reserve(files.files, offered, sys::linux_fd_flags(fd_flags), true);
        if (n > 0) retained = uint32_t(n);
    }
    for (uint32_t i = offered; i < count; ++i) vfs::close(files.files[i]);
    control_truncated |= retained < count;
    return r; // final data + control + header copies precede caller's commit
}

bool peer_credentials(uint64_t fd, uint32_t& pid) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return false;
    sync::ScopedLock guard(g_lock);
    pid = e->peer ? e->peer->owner_pid : 0;
    return true;
}

bool name_of(uint64_t fd, bool peer, char* out, uint32_t& length) {
    FdRef held;
    End* e = end_of(fd, held);
    if (!e) return false;
    sync::ScopedLock guard(g_lock);
    End* x = peer ? e->peer : e;
    length = x ? x->name_length : 0;
    if (x) mem::copy(out, x->name, length);
    return true;
}

}  // namespace neko::linux::unix
