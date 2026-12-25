// The virtual file system: a tree of nodes in the kernel heap (ramfs), device nodes, the initrd
// unpacker and open files (see neko/vfs.hpp).
//
// Locking: one spin lock guards the whole tree, every node and every open file's offset. It is never
// held across a device call (those may block, e.g. the console waiting for a line) or a user-memory
// access; the open file keeps its node alive meanwhile. Copies under the lock are bounded by the
// callers (system calls move at most 64 KiB per call).
//
// Lifetime: a node holds one reference while it is linked into the tree, plus one per open file and
// per working directory. remove() unlinks it; the memory goes when the last reference does.
#include <neko/process.hpp>
#include <neko/runtime.hpp>
#include <neko/vfs.hpp>
#include <neko/ipc.hpp>
#include "linux_internal.hpp" // exact native memfd identity and synchronized size

namespace neko::vfs {

struct Node {
    char name[kMaxName + 1];
    Type type;
    bool linked;    // reachable from the root
    bool borrowed;  // `data` points into the initrd module: not ours to free or to write
    uint32_t id;
    uint32_t refs;
    const void* owner_cookie;   // private: set only by protected ramfs API
    uint32_t owner_generation; // monotonic, never reused; not public Stat::id
    uint64_t owned_subtree;     // number of linked protected nodes including self
    Node* parent;
    Node* children;  // directories, in creation order
    Node* next;      // sibling
    uint32_t child_count;
    uint8_t* data;
    uint64_t size;
    uint64_t capacity;
    const DeviceOps* ops;
    const PerOpenDeviceOps* per_open_ops;  // non-null only for additive per-open control devices
    PerOpenPoll per_open_poll; // separate immutable optional callback; legacy ops ABI unchanged
    void* context;
    uint64_t created_ms;
    uint64_t modified_ms;
    // Nodes of a mounted volume: the driver, its volume and its per-node data.
    const FsOps* fs_ops;
    void* fs;
    void* fs_data;
    bool mount_root;
};

struct File {
    Node* node;
    uint64_t offset;
    uint32_t flags;
    uint32_t refs;
    uint32_t mapping_leases; // positive count, or exclusive unmapped resize bit
    void* per_open_context;
    SharedRamView ram_view; // immutable after open; its source has its own plain File ref
    // Weak ordinary readiness subscriptions; no File ref held here. All
    // linkage/access uses g_watch_lock and final close retires the list.
    FileWatch* watches;
    uint32_t watch_count;
};

namespace {

using namespace proc;  // error codes

sync::SpinLock g_lock;
Node* g_root = nullptr;
Node* g_kernel_cwd = nullptr;  // shared by every kernel thread
Node* g_console = nullptr;
uint32_t g_next_id = 1;
uint64_t g_next_owned_generation = 1; // refuse exhaustion instead of reusing IDs
ConsoleReader g_console_reader = nullptr;

uint64_t g_nodes = 0;
uint64_t g_open_files = 0;
uint64_t g_heap_bytes = 0;
uint64_t g_initrd_bytes = 0;
uint64_t g_initrd_entries = 0;
constexpr uint32_t kMappingResize = 1u << 31;
constexpr uint32_t kMaxMappingLeases = kMappingResize - 1;
sync::SpinLock g_watch_lock;
constexpr uint32_t kMaxFileWatches = 256; // bounded final-close work with IRQs masked

// File refs just became zero; no new try_dup can succeed. The watch lock
// serializes temporary ref acquisition and stable consumer record detach.
// No callback, device operation, or File close occurs while it is held.
void retire_watches(File* f) {
    bool changed = false;
    {
        sync::ScopedLock guard(g_watch_lock);
        uint32_t retired = 0;
        for (auto* w = f->watches; w;) {
            if (w->target != f || ++retired > kMaxFileWatches) panic("vfs: invalid File watch list");
            auto* next = w->next;
            w->target = nullptr;
            w->previous = w->next = nullptr;
            w = next;
        }
        if (retired != f->watch_count) panic("vfs: File watch count mismatch");
        f->watches = nullptr;
        f->watch_count = 0;
        changed = retired != 0;
    }
    if (changed) notify();
}

struct Mount {
    Node* root;
    const FsOps* ops;
    void* fs;
    char source[16];
};
constexpr uint32_t kMaxMounts = 8;
Mount g_mounts[kMaxMounts];

struct Locked {
    Locked() { g_lock.lock(); }
    ~Locked() { g_lock.unlock(); }
};

// ---------------------------------------------------------------- nodes (g_lock held)

Node* new_node(const char* name, uint32_t length, Type type) {
    auto* n = static_cast<Node*>(heap::alloc_zeroed(sizeof(Node)));
    if (!n) return nullptr;
    mem::copy(n->name, name, length);
    n->name[length] = 0;
    n->type = type;
    n->id = g_next_id++;
    n->refs = 1;
    n->created_ms = n->modified_ms = time::uptime_ms();
    ++g_nodes;
    return n;
}

void drop_data(Node* n) {
    if (n->borrowed) g_initrd_bytes -= n->size;
    else if (n->data) {
        g_heap_bytes -= n->capacity;
        heap::free(n->data);
    }
    n->data = nullptr;
    n->borrowed = false;
    n->size = n->capacity = 0;
}

void release(Node* n) {
    if (--n->refs > 0) return;
    drop_data(n);
    if (n->fs_ops && n->fs_data && !n->mount_root) n->fs_ops->release(n->fs, n->fs_data);
    if (n->type == Type::Device && n->ops->release) n->ops->release(n->context);
    heap::free(n);
    --g_nodes;
}

void attach(Node* dir, Node* n) {
    n->fs_ops = dir->fs_ops;  // a node belongs to the volume of its directory
    n->fs = dir->fs;
    n->parent = dir;
    n->next = nullptr;
    n->linked = true;
    Node** tail = &dir->children;
    while (*tail) tail = &(*tail)->next;
    *tail = n;
    ++dir->child_count;
    dir->modified_ms = time::uptime_ms();
}

void detach(Node* n) {  // keeps the tree's reference: the caller releases or re-attaches
    Node* dir = n->parent;
    for (Node** pp = &dir->children; *pp; pp = &(*pp)->next) {
        if (*pp == n) {
            *pp = n->next;
            break;
        }
    }
    --dir->child_count;
    dir->modified_ms = time::uptime_ms();
    n->parent = nullptr;
    n->next = nullptr;
    n->linked = false;
}

Node* child(Node* dir, const char* name, uint32_t length) {
    for (Node* c = dir->children; c; c = c->next)
        if (str::length(c->name) == length && mem::compare(c->name, name, length) == 0) return c;
    return nullptr;
}

Node* cwd() {
    proc::Process* p = proc::current();
    return p && p->cwd ? p->cwd : g_kernel_cwd;
}

// Next component of `p` (skipping slashes): start and length; false at the end.
bool component(const char*& p, const char*& start, uint32_t& length) {
    while (*p == '/') ++p;
    if (!*p) return false;
    start = p;
    while (*p && *p != '/') ++p;
    length = uint32_t(p - start);
    return true;
}

bool is_dot(const char* s, uint32_t n) { return n == 1 && s[0] == '.'; }
bool is_dotdot(const char* s, uint32_t n) { return n == 2 && s[0] == '.' && s[1] == '.'; }

int64_t check_path(const char* path) {
    if (!path || !*path) return kErrNotFound;
    uint64_t n = str::length(path);
    if (n >= kMaxPath) return kErrNameTooLong;
    return 0;
}

Node* start_of(const char* path) { return path[0] == '/' ? g_root : cwd(); }

// The node `path` names.
int64_t walk(const char* path, Node*& out) {
    if (int64_t e = check_path(path)) return e;
    Node* n = start_of(path);
    if (!n->linked && n != g_root) return kErrNotFound;  // the working directory was removed
    const char *p = path, *s;
    uint32_t len;
    while (component(p, s, len)) {
        if (len > kMaxName) return kErrNameTooLong;
        if (n->type != Type::Directory) return kErrNotDirectory;
        if (is_dot(s, len)) continue;
        if (is_dotdot(s, len)) {
            if (n->parent) n = n->parent;
            continue;
        }
        Node* c = child(n, s, len);
        if (!c) return kErrNotFound;
        n = c;
    }
    out = n;
    return 0;
}

// The directory that holds the last component of `path`, and that component.
int64_t walk_parent(const char* path, Node*& dir, char* name) {
    if (int64_t e = check_path(path)) return e;
    Node* n = start_of(path);
    if (!n->linked && n != g_root) return kErrNotFound;
    const char *p = path, *s, *last = nullptr;
    uint32_t len, last_len = 0;
    while (component(p, s, len)) {
        if (len > kMaxName) return kErrNameTooLong;
        if (last) {  // descend into the previous component
            if (n->type != Type::Directory) return kErrNotDirectory;
            if (is_dotdot(last, last_len)) {
                if (n->parent) n = n->parent;
            } else if (!is_dot(last, last_len)) {
                Node* c = child(n, last, last_len);
                if (!c) return kErrNotFound;
                n = c;
            }
        }
        last = s;
        last_len = len;
    }
    if (!last || is_dot(last, last_len) || is_dotdot(last, last_len)) return kErrBadArgument;
    if (n->type != Type::Directory) return kErrNotDirectory;
    mem::copy(name, last, last_len);
    name[last_len] = 0;
    dir = n;
    return 0;
}

// Protected namespace invariants, checked with the VFS lock held. An ordinary
// path can enter by relative paths or aliases: protection follows actual
// node ancestry, never the caller's string prefix.
bool in_owned_ancestry(const Node* n) {
    for (; n; n = n->parent)
        if (n->owner_cookie) return true;
    return false;
}

int64_t protected_mutation(const Node* n) {
    if (in_owned_ancestry(n)) return kErrAccess;
    if (n->owned_subtree) return kErrBusy; // moving/unlinking this ancestor changes protected canonical paths
    return 0;
}

int64_t canonical_owned_path(const char* path) {
    if (int64_t e = check_path(path)) return e;
    if (path[0] != '/' || !path[1]) return kErrBadArgument;
    const char* p = path + 1;
    for (;;) {
        const char* start = p;
        while (*p && *p != '/') ++p;
        uint32_t length = uint32_t(p - start);
        if (length > kMaxName) return kErrNameTooLong;
        if (!length || is_dot(start, length) || is_dotdot(start, length)) return kErrBadArgument;
        if (!*p) return 0;
        ++p; // a repeated/trailing slash creates an empty component and fails
    }
}

int64_t owned_ancestry(const Node* n, const void* owner) {
    for (; n; n = n->parent) {
        if (!n->linked && n != g_root) return kErrNotFound;
        if (n->fs_ops || n->mount_root) return kErrNotSupported;
        if (n->owner_cookie && n->owner_cookie != owner) return kErrAccess;
    }
    return 0;
}

// Creates `name` in `dir` (which must not have it yet).
int64_t make(Node* dir, const char* name, Type type, Node*& out) {
    if (!dir->linked) return kErrNotFound;
    if (in_owned_ancestry(dir)) return kErrAccess;
    Node* n = new_node(name, uint32_t(str::length(name)), type);
    if (!n) return kErrNoMemory;
    attach(dir, n);
    out = n;
    return 0;
}

// Room for `size` bytes of our own (copies borrowed initrd data first).
bool reserve(Node* n, uint64_t size) {
    if (n->borrowed) {
        uint64_t cap = n->size < 64 ? 64 : n->size;
        if (cap < size) cap = size;
        auto* copy = static_cast<uint8_t*>(heap::alloc(cap));
        if (!copy) return false;
        mem::copy(copy, n->data, n->size);
        g_initrd_bytes -= n->size;
        g_heap_bytes += cap;
        n->data = copy;
        n->capacity = cap;
        n->borrowed = false;
    }
    if (size <= n->capacity) return true;
    uint64_t cap = n->capacity ? n->capacity : 64;
    while (cap < size) cap *= 2;
    auto* grown = static_cast<uint8_t*>(heap::realloc(n->data, cap));
    if (!grown) return false;
    g_heap_bytes += cap - n->capacity;
    n->data = grown;
    n->capacity = cap;
    return true;
}

int64_t resize(Node* n, uint64_t size) {
    if (size == n->size) return 0;
    if (size == 0) {
        drop_data(n);
    } else {
        if (!reserve(n, size)) return kErrNoMemory;
        if (size > n->size) mem::set(n->data + n->size, 0, size - n->size);
        n->size = size;
    }
    n->modified_ms = time::uptime_ms();
    return 0;
}

int64_t generated_read(void* context, uint64_t offset, void* buffer, uint64_t length);

// Under the VFS lock: a generated file reports 0 (its generator may take sleeping locks).
uint64_t size_of(const Node* n) {
    if (n->type == Type::Directory) return n->child_count;
    if (n->type == Type::Device && n->ops->read == generated_read) return 0;
    if (n->type == Type::Device) return n->ops->size ? n->ops->size(n->context) : 0;
    return n->size;
}

void fill_stat(const Node* n, Stat& out) {
    mem::set(&out, 0, sizeof(out));
    out.type = n->type;
    out.id = n->id;
    out.size = size_of(n);
    out.created_ms = n->created_ms;
    out.modified_ms = n->modified_ms;
}

File* new_file(Node* n, uint32_t flags) {
    auto* f = static_cast<File*>(heap::alloc_zeroed(sizeof(File)));
    if (!f) return nullptr;
    f->node = n;
    f->flags = flags;
    f->refs = 1;
    ++n->refs;
    ++g_open_files;
    return f;
}

// ---------------------------------------------------------------- devices

int64_t console_read(void*, uint64_t, void* buffer, uint64_t length) {
    ConsoleReader reader = __atomic_load_n(&g_console_reader, __ATOMIC_ACQUIRE);
    return reader ? reader(static_cast<uint8_t*>(buffer), length) : 0;
}

int64_t console_write(void*, uint64_t, const void* buffer, uint64_t length) {
    auto* src = static_cast<const char*>(buffer);
    char chunk[257];
    for (uint64_t done = 0; done < length;) {
        uint64_t n = length - done < 256 ? length - done : 256;
        mem::copy(chunk, src + done, n);
        chunk[n] = 0;
        // A NUL inside the data would end term::write early: print the rest separately.
        for (uint64_t i = 0; i < n;) {
            term::write(chunk + i);
            i += str::length(chunk + i) + 1;
        }
        done += n;
    }
    return int64_t(length);
}

int64_t null_read(void*, uint64_t, void*, uint64_t) { return 0; }
int64_t null_write(void*, uint64_t, const void*, uint64_t length) { return int64_t(length); }
int64_t zero_read(void*, uint64_t, void* buffer, uint64_t length) {
    mem::set(buffer, 0, length);
    return int64_t(length);
}

const DeviceOps kConsoleOps = {console_read, console_write, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
const DeviceOps kNullOps = {null_read, null_write, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
const DeviceOps kZeroOps = {zero_read, null_write, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

// ---------------------------------------------------------------- pipes

constexpr uint32_t kPipeSize = 64 * 1024;

struct Pipe {
    sync::SpinLock lock;
    uint8_t* data;
    uint32_t head;   // next byte to read
    uint32_t count;  // bytes buffered
    uint32_t readers, writers;  // open ends
    uint32_t waiting_readers, waiting_writers;
    sync::Semaphore readable, writable;  // "something changed" for the waiters
};

// Wakes everyone waiting on one side (pipe lock held); they re-check and wait again if needed.
void wake(sync::Semaphore& s, uint32_t& waiting) {
    while (waiting) {
        --waiting;
        s.signal();
    }
}

int64_t pipe_read(void* context, uint64_t, void* buffer, uint64_t length) {
    auto* p = static_cast<Pipe*>(context);
    auto* out = static_cast<uint8_t*>(buffer);
    if (length == 0) return 0;
    for (;;) {
        p->lock.lock();
        if (p->count > 0) {
            uint64_t n = p->count < length ? p->count : length;
            for (uint64_t i = 0; i < n; ++i) out[i] = p->data[(p->head + i) % kPipeSize];
            p->head = uint32_t((p->head + n) % kPipeSize);
            p->count -= uint32_t(n);
            wake(p->writable, p->waiting_writers);
            p->lock.unlock();
            notify();  // writers polling for space
            return int64_t(n);
        }
        if (p->writers == 0) {
            p->lock.unlock();
            return 0;  // end of input
        }
        ++p->waiting_readers;
        p->lock.unlock();
        if (!p->readable.wait_interruptible()) return kErrInterrupted;
    }
}

int64_t pipe_write(void* context, uint64_t, const void* buffer, uint64_t length) {
    auto* p = static_cast<Pipe*>(context);
    auto* in = static_cast<const uint8_t*>(buffer);
    uint64_t done = 0;
    while (done < length) {
        p->lock.lock();
        if (p->readers == 0) {
            p->lock.unlock();
            return kErrBrokenPipe;
        }
        if (p->count < kPipeSize) {
            uint64_t n = kPipeSize - p->count;
            if (n > length - done) n = length - done;
            uint32_t tail = (p->head + p->count) % kPipeSize;
            for (uint64_t i = 0; i < n; ++i) p->data[(tail + i) % kPipeSize] = in[done + i];
            p->count += uint32_t(n);
            done += n;
            wake(p->readable, p->waiting_readers);
            p->lock.unlock();
            notify();
            continue;
        }
        ++p->waiting_writers;
        p->lock.unlock();
        if (!p->writable.wait_interruptible()) return done ? int64_t(done) : kErrInterrupted;
    }
    return int64_t(done);
}

void pipe_close(void* context, uint32_t flags) {
    auto* p = static_cast<Pipe*>(context);
    p->lock.lock();
    if (flags & kRead) --p->readers;
    if (flags & kWrite) --p->writers;
    wake(p->readable, p->waiting_readers);  // readers see the end, writers see the broken pipe
    wake(p->writable, p->waiting_writers);
    p->lock.unlock();
    notify();
}

uint32_t pipe_poll(void* context, uint32_t) {
    auto* p = static_cast<Pipe*>(context);
    sync::ScopedLock guard(p->lock);
    uint32_t r = 0;
    if (p->count > 0 || p->writers == 0) r |= kPollIn;   // data, or the end of input
    if (p->count < kPipeSize) r |= kPollOut;
    if (p->writers == 0 || p->readers == 0) r |= kPollHup;
    return r;
}

void pipe_release(void* context) {
    auto* p = static_cast<Pipe*>(context);
    heap::free(p->data);
    heap::free(p);
}

const DeviceOps kPipeOps = {pipe_read, pipe_write, nullptr, pipe_close, pipe_release, nullptr, pipe_poll, nullptr, nullptr};

Node* make_dir_locked(Node* dir, const char* name) {
    Node* existing = child(dir, name, uint32_t(str::length(name)));
    if (existing) return existing->type == Type::Directory ? existing : nullptr;
    Node* n = nullptr;
    make(dir, name, Type::Directory, n);
    return n;
}

Node* make_device_locked(Node* dir, const char* name, const DeviceOps* ops, void* context) {
    Node* n = nullptr;
    if (make(dir, name, Type::Device, n) < 0) return nullptr;
    n->ops = ops;
    n->context = context;
    return n;
}

// ---------------------------------------------------------------- tar (ustar)

uint64_t octal(const uint8_t* s, uint32_t n) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n && s[i] >= '0' && s[i] <= '7'; ++i) v = v * 8 + (s[i] - '0');
    return v;
}

bool tar_header_ok(const uint8_t* h) {
    if (mem::compare(h + 257, "ustar", 5) != 0) return false;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < 512; ++i) sum += (i >= 148 && i < 156) ? ' ' : h[i];
    return sum == octal(h + 148, 8);
}

bool all_zero(const uint8_t* p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

// Walks `rel` below `base`, creating missing directories, and returns the directory holding
// the last component (copied to `last`); with `last` null every component is a directory.
Node* make_dirs_locked(Node* base, const char* rel, char* last) {
    Node* dir = base;
    if (in_owned_ancestry(dir)) return nullptr;
    const char *p = rel, *s;
    uint32_t len;
    char name[kMaxName + 1];
    bool have = false;
    while (component(p, s, len)) {
        if (len > kMaxName) return nullptr;
        if (have) {
            dir = make_dir_locked(dir, name);
            if (!dir || in_owned_ancestry(dir)) return nullptr;
        }
        if (is_dot(s, len) || is_dotdot(s, len)) {  // archives we build never contain "..": just skip
            have = false;
            continue;
        }
        mem::copy(name, s, len);
        name[len] = 0;
        have = true;
    }
    if (!last) {
        Node* result = have ? make_dir_locked(dir, name) : dir;
        return result && !in_owned_ancestry(result) ? result : nullptr;
    }
    if (!have) return nullptr;
    str::copy(last, name, kMaxName + 1);
    return dir;
}

}  // namespace

// ---------------------------------------------------------------- setup

void init() {
    Locked guard;
    if (g_root) return;
    g_root = new_node("", 0, Type::Directory);
    if (!g_root) panic("vfs: out of memory for the root directory");
    g_root->linked = true;
    g_kernel_cwd = g_root;
    ++g_root->refs;
    Node* dev = make_dir_locked(g_root, "dev");
    make_dir_locked(g_root, "bin");
    make_dir_locked(g_root, "etc");
    make_dir_locked(g_root, "tmp");
    make_dir_locked(g_root, "mnt");
    if (!dev) panic("vfs: out of memory for /dev");
    g_console = make_device_locked(dev, "console", &kConsoleOps, nullptr);
    make_device_locked(dev, "null", &kNullOps, nullptr);
    make_device_locked(dev, "zero", &kZeroOps, nullptr);
    if (!g_console) panic("vfs: out of memory for /dev/console");
}

int64_t unpack_tar(const char* directory, const void* data, uint64_t size) {
    auto* p = static_cast<const uint8_t*>(data);
    Node* base;
    {
        Locked guard;
        int64_t e = walk(directory, base);
        if (e < 0) return e;
        if (base->type != Type::Directory) return kErrNotDirectory;
    }
    int64_t entries = 0;
    for (uint64_t at = 0; at + 512 <= size;) {
        const uint8_t* h = p + at;
        if (all_zero(h, 512)) break;  // end of archive
        if (!tar_header_ok(h)) return entries ? entries : kErrBadArgument;
        uint64_t file_size = octal(h + 124, 12);
        uint64_t data_at = at + 512;
        if (data_at + file_size > size) return kErrBadArgument;
        at = data_at + mem::align_up(file_size, 512);

        char path[kMaxPath];  // prefix "/" name
        uint32_t n = 0;
        for (uint32_t i = 0; i < 155 && h[345 + i] && n < kMaxPath - 2; ++i) path[n++] = char(h[345 + i]);
        if (n) path[n++] = '/';
        for (uint32_t i = 0; i < 100 && h[i] && n < kMaxPath - 1; ++i) path[n++] = char(h[i]);
        path[n] = 0;

        uint8_t type = h[156];
        Locked guard;
        if (type == '5') {
            if (make_dirs_locked(base, path, nullptr)) ++entries;
        } else if (type == '0' || type == 0) {
            char name[kMaxName + 1];
            Node* dir = make_dirs_locked(base, path, name);
            if (!dir) continue;
            Node* f = child(dir, name, uint32_t(str::length(name)));
            if (f && f->type != Type::File) continue;
            if (!f && make(dir, name, Type::File, f) < 0) continue;
            drop_data(f);
            f->data = const_cast<uint8_t*>(p + data_at);
            f->size = f->capacity = file_size;
            f->borrowed = true;
            g_initrd_bytes += file_size;
            ++entries;
        }
        // links, devices and FIFOs are skipped
    }
    Locked guard;
    g_initrd_entries += uint64_t(entries);
    return entries;
}

void add_module(const char* path, const void* data, uint64_t size) {
    if (!path || !data) return;
    auto* bytes = static_cast<const uint8_t*>(data);
    if (size >= 512 && tar_header_ok(bytes)) {
        int64_t n = unpack_tar("/", data, size);
        term::write("[neko] initrd: ");
        if (n < 0) {
            term::write("\x1b[93mbroken archive\x1b[0m ");
            term::write(path);
            term::write("\n");
            return;
        }
        term::write_udec(uint64_t(n));
        term::write(" entries (");
        term::write_size(size);
        term::write(") from ");
        term::write(path);
        term::write(" unpacked into /\n");
        return;
    }
    // Any other module (an extra module_path line in limine.conf) becomes /bin/NAME.
    const char* base = path;
    for (const char* c = path; *c; ++c)
        if (*c == '/') base = c + 1;
    if (!*base || str::length(base) > kMaxName) return;
    Locked guard;
    Node* bin = make_dir_locked(g_root, "bin");
    if (!bin || child(bin, base, uint32_t(str::length(base)))) return;
    Node* f = nullptr;
    if (make(bin, base, Type::File, f) < 0) return;
    f->data = const_cast<uint8_t*>(bytes);
    f->size = f->capacity = size;
    f->borrowed = true;
    g_initrd_bytes += size;
}

// ---------------------------------------------------------------- files

// The caller owns one node ref and has released the namespace lock. This
// is shared by named opens and private unpublished per-open objects.
namespace {
constexpr uint64_t kMaxRamView = ipc::kMaxShm;
constexpr uint32_t kMapRights = kRead | kWrite;

// Exact existing private DeviceOps identities; no arbitrary legacy map
// callback is admitted as the source of a new shared-RAM view.
bool ordinary_ram_size(File* source, uint64_t& size) {
    size = 0;
    return source && !source->node->per_open_ops &&
           (ipc::shared_memory_size_of(source, size) ||
            linux::events::memfd_size_of(source, size));
}

bool view_fits(const SharedRamView& view) {
    uint64_t size = 0;
    return ordinary_ram_size(view.source, size) &&
           view.offset <= size && view.extent <= size - view.offset;
}

int64_t bind_ram_view(PerOpenRamView resolve, void* context, uint32_t flags, SharedRamView& retained) {
    SharedRamView view{};
    const int64_t result = resolve(context, flags, view);
    if (result) return result < 0 ? result : kErrIo;
    if (!view.source || !view.extent || view.extent > kMaxRamView ||
        ((view.offset | view.extent) & (pmm::kPageSize - 1)) ||
        view.extent > ~uint64_t(0) - view.offset) return kErrBadArgument;
    if ((view.rights != kRead && view.rights != kMapRights) ||
        view.rights != (flags & kMapRights) ||
        (view.source->flags & view.rights) != view.rights) return kErrAccess;
    // The resolver's context owns a real live source reference. Duplicate
    // independently before storing anything in the frontend File.
    File* source = try_dup(view.source);
    if (!source) return kErrLimit;
    uint64_t size = 0;
    const int64_t status = !ordinary_ram_size(source, size) ? kErrNotSupported :
        (view.offset > size || view.extent > size - view.offset) ? kErrBadArgument : 0;
    if (status) { close(source); return status; }
    view.source = source;
    retained = view;
    return 0;
}

int64_t finish_retained_open(Node* n, uint32_t flags, File*& out, PerOpenRamView resolve = nullptr) {
    int64_t e = 0;
    bool device_opened = false;
    void* opened_context = nullptr;
    SharedRamView ram_view{};
    const auto* per_open = n->type == Type::Device ? n->per_open_ops : nullptr;
    if (per_open) {
        e = per_open->open(n->context, flags, opened_context);
        if (e > 0 || (e == 0 && !opened_context)) e = kErrIo;
        if (!e && resolve) e = bind_ram_view(resolve, opened_context, flags, ram_view);
    } else if (n->type == Type::Device && n->ops->open) {  // may refuse (an exclusive device that is taken)
        e = n->ops->open(n->context, flags);
        device_opened = e == 0;
    }
    if (e < 0) {
    } else if (n->type == Type::Directory && (flags & kWrite)) e = kErrIsDirectory;
    else if (n->type == Type::File && (flags & kTruncate)) {
        if (n->fs_ops) e = n->fs_ops->truncate(n->fs, n, 0);
        else {
            Locked guard;
            e = resize(n, 0);
        }
    }
    if (e == 0) {
        Locked guard;
        out = new_file(n, flags);
        if (!out) e = kErrNoMemory;
        else {
            out->per_open_context = opened_context;
            out->ram_view = ram_view;
            ram_view = {}; // transferred only to a successful actual File
        }
    }
    if (e < 0 && per_open && opened_context) per_open->close(opened_context, flags);
    if (e < 0 && device_opened && n->ops->close) n->ops->close(n->context, flags);
    close(ram_view.source); // failure only, outside the namespace lock
    node_release(n);
    return e;
}
} // namespace

int64_t open(const char* path, uint32_t flags, File*& out) {
    out = nullptr;
    if (!(flags & (kRead | kWrite))) return kErrBadArgument;
    if ((flags & kTruncate) && !(flags & kWrite)) return kErrBadArgument;
    Node* n = nullptr;  // with one extra reference while we work on it
    for (int attempt = 0;; ++attempt) {
        g_lock.lock();
        int64_t e = walk(path, n);
        if (e == 0) {
            if ((flags & kCreate) && (flags & kExclusive)) {
                g_lock.unlock();
                return kErrExists;
            }
            ++n->refs;
            g_lock.unlock();
            break;
        }
        if (e != kErrNotFound || !(flags & kCreate)) {
            g_lock.unlock();
            return e;
        }
        Node* dir;
        char name[kMaxName + 1];
        e = walk_parent(path, dir, name);
        if (e == 0 && in_owned_ancestry(dir)) e = kErrAccess;
        if (e == 0 && !dir->fs_ops) {  // ramfs: create it right here
            e = make(dir, name, Type::File, n);
            if (e == 0) ++n->refs;
        }
        if (e < 0 || !dir->fs_ops) {
            g_lock.unlock();
            if (e < 0) return e;
            break;
        }
        ++dir->refs;  // a mounted volume: the driver writes the entry (I/O, so without the lock)
        g_lock.unlock();
        e = dir->fs_ops->create(dir->fs, dir, name, Type::File, n);
        node_release(dir);
        if (e == kErrExists && attempt < 3) continue;  // created meanwhile: open that one
        if (e < 0) return e;
        break;
    }
    return finish_retained_open(n, flags, out);
}

int64_t read(File* f, void* buffer, uint64_t length) {
    if (!f) return kErrBadFd;
    if (!(f->flags & kRead)) return kErrAccess;
    Node* n = f->node;
    if (n->type == Type::Device) {
        if (!n->ops->read) return kErrNotSupported;
        if (!n->ops->size) return n->ops->read(n->context, 0, buffer, length);
        uint64_t at = __atomic_load_n(&f->offset, __ATOMIC_ACQUIRE);
        int64_t r = n->ops->read(n->context, at, buffer, length);
        if (r > 0) __atomic_store_n(&f->offset, at + uint64_t(r), __ATOMIC_RELEASE);
        return r;
    }
    if (n->type == Type::Directory) return kErrIsDirectory;
    if (n->fs_ops) {
        uint64_t at = __atomic_load_n(&f->offset, __ATOMIC_ACQUIRE);
        int64_t r = n->fs_ops->read(n->fs, n, at, buffer, length);
        if (r > 0) __atomic_store_n(&f->offset, at + uint64_t(r), __ATOMIC_RELEASE);
        return r;
    }
    Locked guard;
    if (f->offset >= n->size) return 0;
    uint64_t count = n->size - f->offset;
    if (count > length) count = length;
    mem::copy(buffer, n->data + f->offset, count);
    f->offset += count;
    return int64_t(count);
}

int64_t read_at(File* f, uint64_t offset, void* buffer, uint64_t length) {
    if (!f) return kErrBadFd;
    if (!(f->flags & kRead)) return kErrAccess;
    Node* n = f->node;
    if (n->type != Type::File) return kErrNotSupported;
    if (!length) return 0;
    if (!buffer || offset > ~uint64_t(0) - length || length > uint64_t(INT64_MAX)) return kErrBadArgument;
    if (n->fs_ops) return n->fs_ops->read(n->fs, n, offset, buffer, length);
    Locked guard;
    if (offset >= n->size) return 0;
    uint64_t count = n->size - offset < length ? n->size - offset : length;
    mem::copy(buffer, n->data + offset, count);
    return int64_t(count);
}

int64_t write(File* f, const void* buffer, uint64_t length) {
    if (!f) return kErrBadFd;
    if (!(f->flags & kWrite)) return kErrAccess;
    Node* n = f->node;
    if (n->type == Type::Device) {
        if (!n->ops->write) return kErrNotSupported;
        if (!n->ops->size) return n->ops->write(n->context, 0, buffer, length);
        uint64_t at = (f->flags & kAppend) ? n->ops->size(n->context) : __atomic_load_n(&f->offset, __ATOMIC_ACQUIRE);
        int64_t r = n->ops->write(n->context, at, buffer, length);
        if (r > 0) __atomic_store_n(&f->offset, at + uint64_t(r), __ATOMIC_RELEASE);
        return r;
    }
    if (n->type == Type::Directory) return kErrIsDirectory;
    if (length == 0) return 0;
    if (n->fs_ops) {
        uint64_t at = (f->flags & kAppend) ? node_size(n) : __atomic_load_n(&f->offset, __ATOMIC_ACQUIRE);
        if (at + length < at) return kErrBadArgument;
        int64_t r = n->fs_ops->write(n->fs, n, at, buffer, length);
        if (r > 0) __atomic_store_n(&f->offset, at + uint64_t(r), __ATOMIC_RELEASE);
        return r;
    }
    Locked guard;
    uint64_t at = (f->flags & kAppend) ? n->size : f->offset;
    if (at + length < at) return kErrBadArgument;
    uint64_t end = at + length;
    if (!reserve(n, end > n->size ? end : n->size)) return kErrNoMemory;
    if (at > n->size) mem::set(n->data + n->size, 0, at - n->size);  // a hole after seeking past the end
    mem::copy(n->data + at, buffer, length);
    if (end > n->size) n->size = end;
    n->modified_ms = time::uptime_ms();
    f->offset = end;
    return int64_t(length);
}

int64_t seek(File* f, int64_t offset, int32_t whence) {
    if (!f) return kErrBadFd;
    Node* n = f->node;
    bool device = n->type == Type::Device;
    if (device && !n->ops->size) return kErrNotSupported;
    uint64_t end = device ? n->ops->size(n->context) : 0;  // outside the lock: drivers may block
    Locked guard;
    int64_t base;
    switch (whence) {
        case kSeekSet: base = 0; break;
        case kSeekCurrent: base = int64_t(f->offset); break;
        case kSeekEnd: base = int64_t(device ? end : n->size); break;
        default: return kErrBadArgument;
    }
    int64_t to = base + offset;
    if (to < 0 || (offset > 0 && to < base)) return kErrBadArgument;
    f->offset = uint64_t(to);
    return to;
}

int64_t truncate(File* f, uint64_t size) {
    if (!f) return kErrBadFd;
    if (!(f->flags & kWrite)) return kErrAccess;
    if (f->node->type != Type::File) return f->node->type == Type::Directory ? kErrIsDirectory : kErrNotSupported;
    if (f->node->fs_ops) return f->node->fs_ops->truncate(f->node->fs, f->node, size);
    Locked guard;
    return resize(f->node, size);
}

int64_t fstat(File* f, Stat& out) {
    if (!f) return kErrBadFd;
    Locked guard;
    fill_stat(f->node, out);
    return 0;
}

int64_t readdir(File* f, uint32_t index, DirEntry& out) {
    if (!f) return kErrBadFd;
    Locked guard;
    if (f->node->type != Type::Directory) return kErrNotDirectory;
    Node* c = f->node->children;
    for (uint32_t i = 0; c && i < index; ++i) c = c->next;
    if (!c) return 0;
    mem::set(&out, 0, sizeof(out));
    str::copy(reinterpret_cast<char*>(out.name), c->name, sizeof(out.name));
    out.type = c->type;
    out.size = size_of(c);
    return 1;
}

File* dup(File* f) { return try_dup(f); }

File* try_dup(File* f) {
    if (!f) return nullptr;
    uint32_t refs = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
    while (refs && refs != UINT32_MAX) {
        if (__atomic_compare_exchange_n(&f->refs, &refs, refs + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return f;
    }
    return nullptr;
}

void close(File* f) {
    if (!f || __atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    if (__atomic_load_n(&f->mapping_leases, __ATOMIC_ACQUIRE))
        panic("vfs: last File close with a live mapping or resize lease");
    retire_watches(f); // weak event subscriptions cannot outlive the actual File
    Node* n = f->node;
    if (n->type == Type::Device) {
        if (n->per_open_ops) n->per_open_ops->close(f->per_open_context, f->flags);
        else if (n->ops->close) n->ops->close(n->context, f->flags);
    }
    // A view's native context may release its own source reference in close;
    // this independent VFS ref survives that callback. No mapping lease is
    // left here, and this close must not run under the namespace lock.
    close(f->ram_view.source);
    {
        Locked guard;
        release(f->node);
        --g_open_files;
    }
    heap::free(f);
}

namespace {
// Atomic single-File receipt. Call only on an admitted actual source or
// a bound frontend. The caller already retains that File independently.
int64_t retain_mapping_ref(File* source, File*& held) {
    held = nullptr;
    File* ref = try_dup(source);
    if (!ref) return kErrLimit;
    uint32_t state = __atomic_load_n(&ref->mapping_leases, __ATOMIC_ACQUIRE);
    while (!(state & kMappingResize) && state < kMaxMappingLeases) {
        if (__atomic_compare_exchange_n(&ref->mapping_leases, &state, state + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            held = ref;
            return 0;
        }
    }
    // The caller's actual source ref prevents final close.
    close(ref);
    return state & kMappingResize ? kErrBusy : kErrLimit;
}

void drop_mapping_count(File* held) {
    if (!held) panic("vfs: missing mapping owner");
    uint32_t state = __atomic_load_n(&held->mapping_leases, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!state || state & kMappingResize) panic("vfs: invalid mapping lease release");
        if (__atomic_compare_exchange_n(&held->mapping_leases, &state, state - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}

void release_mapping_ref(File* held) {
    drop_mapping_count(held);
    close(held);
}

bool has_mapping_count(const File* held) {
    if (!held) return false;
    const uint32_t state = __atomic_load_n(&held->mapping_leases, __ATOMIC_ACQUIRE);
    return state && !(state & kMappingResize);
}

int64_t retain_view_pair(File* source, File*& held) {
    // The immutable view owns a plain ref throughout. Both backend and
    // frontend acquire one separate ref+lease for this mapping. Rollback
    // cannot invoke a last-close callback (also when cloning under proc lock).
    held = nullptr;
    File* backend = nullptr;
    int64_t result = retain_mapping(source->ram_view.source, backend);
    if (result < 0) return result;
    result = retain_mapping_ref(source, held);
    if (result < 0) release_mapping_ref(backend);
    // On success, the frontend mapping ref implicitly owns the EXACT
    // backend mapping ref as well, identified by its immutable view.
    return result;
}
} // namespace

int64_t retain_mapping(File* source, File*& held) {
    held = nullptr;
    if (!source) return kErrBadFd;
    if (source->node->type != Type::Device || source->node->per_open_ops || !source->node->ops || !source->node->ops->map)
        return kErrNotSupported;
    if (!(source->flags & kRead)) return kErrAccess;
    return retain_mapping_ref(source, held);
}

int64_t prepare_mapping(File* source, uint64_t length, uint32_t rights, File*& held) {
    held = nullptr;
    if (!source) return kErrBadFd;
    if (rights != kRead && rights != kMapRights) return kErrBadArgument;
    if ((source->flags & rights) != rights) return kErrAccess;
    const auto& view = source->ram_view;
    if (!view.source) return retain_mapping(source, held); // unchanged legacy admission
    if (length != view.extent) return kErrBadArgument; // exact raw length, no rounding
    if ((view.rights & rights) != rights) return kErrAccess;
    File* backend = nullptr;
    int64_t result = retain_mapping(view.source, backend);
    if (result < 0) return result;
    // This is outside the Process spin lock. The backend's live mapping
    // lease excludes actual memfd shrink; growth never invalidates frames.
    if (!view_fits(view)) {
        release_mapping_ref(backend);
        return kErrBadArgument;
    }
    result = retain_mapping_ref(source, held);
    if (result < 0) release_mapping_ref(backend);
    return result; // complete pair only on success
}

int64_t clone_mapping(File* source, File*& held) {
    held = nullptr;
    // Only a committed, retained mapping under its process transaction.
    // No device callback, source-size query, allocation or sleeping here.
    if (!mapping_active(source)) return kErrBadArgument;
    return source->ram_view.source ? retain_view_pair(source, held) : retain_mapping(source, held);
}

void release_mapping(File* held) {
    if (!held) panic("vfs: missing mapping owner");
    File* backend = held->ram_view.source;
    drop_mapping_count(held);
    // The caller has already removed all PTEs and acknowledged TLBs (or
    // destroyed the inactive address space). Only now can shrink proceed.
    // The frontend still pins its plain backend source until final close.
    if (backend) release_mapping_ref(backend);
    close(held);
}

bool mapping_active(const File* held) {
    return has_mapping_count(held) &&
           (!held->ram_view.source || has_mapping_count(held->ram_view.source));
}

bool begin_unmapped_resize(File* held) {
    if (!held) return false;
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&held->mapping_leases, &expected, kMappingResize, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void end_unmapped_resize(File* held) {
    uint32_t expected = kMappingResize;
    if (!held || !__atomic_compare_exchange_n(&held->mapping_leases, &expected, 0, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        panic("vfs: invalid unmapped resize lease release");
}

uint32_t flags(File* f) { return f ? f->flags : 0; }

namespace {

const DeviceOps kNoOps = {};

SocketIo g_socket_read = nullptr, g_socket_write = nullptr;
SocketClose g_socket_close = nullptr;
SocketPoll g_socket_poll = nullptr;

int64_t socket_read(void* context, uint64_t, void* buffer, uint64_t length) {
    return g_socket_read ? g_socket_read(context, static_cast<uint8_t*>(buffer), length) : kErrNotSupported;
}
int64_t socket_write(void* context, uint64_t, const void* buffer, uint64_t length) {
    return g_socket_write ? g_socket_write(context, static_cast<uint8_t*>(const_cast<void*>(buffer)), length) : kErrNotSupported;
}
void socket_close(void* context, uint32_t) {
    if (g_socket_close) g_socket_close(context);
}
uint32_t socket_poll(void* context, uint32_t) { return g_socket_poll ? g_socket_poll(context) : kPollIn | kPollOut; }

const DeviceOps kSocketOps = {socket_read, socket_write, nullptr, socket_close, nullptr, nullptr, socket_poll, nullptr, nullptr};

}  // namespace

void set_socket_callbacks(SocketIo read, SocketIo write, SocketClose close, SocketPoll poll) {
    g_socket_read = read;
    g_socket_write = write;
    g_socket_close = close;
    g_socket_poll = poll;
}

File* open_socket(void* context) {
    Locked guard;
    Node* n = new_node("socket", 6, Type::Device);
    if (!n) return nullptr;
    n->ops = &kSocketOps;
    n->context = context;
    File* f = new_file(n, kRead | kWrite);
    release(n);  // the open file keeps it (or, on failure, it goes now)
    return f;
}

void* socket_context(File* f) {
    if (!f || f->node->type != Type::Device || f->node->ops != &kSocketOps) return nullptr;
    return f->node->context;
}

File* open_object(const char* name, const DeviceOps* ops, void* context, uint32_t flags) {
    Locked guard;
    Node* n = new_node(name, uint32_t(str::length(name)), Type::Device);  // anonymous: never linked into the tree
    if (!n) return nullptr;
    n->ops = ops;
    n->context = context;
    File* f = new_file(n, flags);
    if (!f) n->ops = &kNoOps;  // the context stays the caller's: its release must not run
    release(n);                // the open file keeps the node
    return f;
}

namespace {
int64_t open_per_open_impl(const PerOpenDeviceOps* ops, PerOpenPoll readiness, void* node_context,
                           uint32_t flags, File*& out, PerOpenRamView resolve = nullptr) {
    out = nullptr;
    if (!ops || !ops->open || !ops->close || !(flags & (kRead | kWrite)) ||
        ((flags & kTruncate) && !(flags & kWrite)) || (readiness && resolve)) return kErrBadArgument;
    Node* n;
    {
        Locked guard;
        n = new_node("per-open", 8, Type::Device); // never linked or addressable by name
        if (!n) return kErrNoMemory;
        n->ops = &kNoOps;
        n->per_open_ops = ops;
        n->per_open_poll = readiness;
        n->context = node_context;
    }
    return finish_retained_open(n, flags, out, resolve); // consumes the private node ref
}
} // namespace

int64_t open_per_open_object(const PerOpenDeviceOps* ops, void* node_context, uint32_t flags, File*& out) {
    return open_per_open_impl(ops, nullptr, node_context, flags, out);
}

int64_t open_per_open_poll_object(const PerOpenDeviceOps* ops, PerOpenPoll readiness, void* node_context,
                                  uint32_t flags, File*& out) {
    out = nullptr;
    if (!readiness) return kErrBadArgument;
    return open_per_open_impl(ops, readiness, node_context, flags, out);
}

int64_t open_per_open_shared_object(const PerOpenDeviceOps* ops, PerOpenRamView resolve,
                                    void* node_context, uint32_t flags, File*& out) {
    out = nullptr;
    if (!resolve || (flags != kRead && flags != kMapRights)) return kErrBadArgument;
    return open_per_open_impl(ops, nullptr, node_context, flags, out, resolve);
}

void* object_context(File* f, const DeviceOps* ops) {
    if (!f || f->node->type != Type::Device || f->node->ops != ops || f->node->per_open_ops) return nullptr;
    return f->node->context;
}

void* per_open_context(File* f, const PerOpenDeviceOps* ops) {
    if (!f || !ops || f->node->type != Type::Device || f->node->per_open_ops != ops)
        return nullptr;
    return f->per_open_context;
}

int64_t acquire_current_per_open(int64_t fd, const PerOpenDeviceOps* ops, uint32_t required,
                                 File*& f, void*& context) {
    f = nullptr;
    context = nullptr;
    if (!ops || (required & ~(kRead | kWrite))) return kErrBadArgument;
    auto* p = proc::fd_current();
    if (!p || fd < 0 || uint64_t(fd) >= proc::kMaxFiles) return kErrBadFd;
    // As in proc::sys::take(), the slot owns a reference for as long as this
    // lock protects it. Pin it before dropping the lock or looking at a
    // context beyond the fd table transaction.
    sync::ScopedLock guard(p->lock);
    File* candidate = p->files[fd];
    void* state = per_open_context(candidate, ops);
    if (!state) return kErrBadFd;
    if ((candidate->flags & required) != required) return kErrAccess;
    f = try_dup(candidate);
    if (!f) return kErrLimit;
    context = state;
    return 0;
}

// ---------------------------------------------------------------- poll
//
// One wake-up for everybody: notify() bumps nothing per file, it just signals every poller, which looks
// at its files again. Cheap enough for a handful of waiting programs, and nothing can be missed: a poller
// is queued before it looks, so a notify() that comes after the look always reaches its semaphore.

int64_t watch_attach(File* held, FileWatch& watch) {
    if (!held) return kErrBadFd;
    sync::ScopedLock guard(g_watch_lock);
    if (watch.target || watch.previous || watch.next) return kErrBusy;
    if (!__atomic_load_n(&held->refs, __ATOMIC_ACQUIRE)) return kErrBadFd;
    if (held->watch_count >= kMaxFileWatches) return kErrLimit;
    watch.target = held;
    watch.next = held->watches;
    if (watch.next) watch.next->previous = &watch;
    held->watches = &watch;
    ++held->watch_count;
    return 0;
}

void watch_detach(FileWatch& watch) {
    sync::ScopedLock guard(g_watch_lock);
    File* target = watch.target;
    if (!target) {
        if (watch.previous || watch.next) panic("vfs: detached watch linkage");
        return;
    }
    if (!target->watch_count || (watch.previous ? watch.previous->next != &watch : target->watches != &watch) ||
        (watch.next && watch.next->previous != &watch)) panic("vfs: invalid watch unlink");
    if (watch.previous) watch.previous->next = watch.next;
    else target->watches = watch.next;
    if (watch.next) watch.next->previous = watch.previous;
    --target->watch_count;
    watch.target = nullptr;
    watch.previous = watch.next = nullptr;
}

bool watch_attached(const FileWatch& watch) {
    sync::ScopedLock guard(g_watch_lock);
    return watch.target != nullptr;
}

bool watch_matches(const FileWatch& watch, File* held) {
    sync::ScopedLock guard(g_watch_lock);
    return held && watch.target == held;
}

File* watch_acquire(const FileWatch& watch) {
    sync::ScopedLock guard(g_watch_lock);
    // Final close must take this same lock before freeing the target. If
    // refs already reached zero, try_dup refuses resurrection safely.
    return try_dup(watch.target);
}

bool supports_poll_events(File* held) {
    if (!held || held->node->type != Type::Device) return false;
    const Node* n = held->node;
    if (n->per_open_ops) return n->per_open_poll && held->per_open_context;
    return n->ops && n->ops->poll;
}

namespace {

struct PollWaiter {
    sync::Semaphore wake;
    PollWaiter* next;
};
sync::SpinLock g_poll_lock;
PollWaiter* g_pollers = nullptr;
uint64_t g_poll_revision; // change sequence, not an object/capability identity
constexpr uint64_t kPollWaitSliceMs = 60000;
constexpr uint64_t poll_deadline(uint64_t now, uint64_t timeout) {
    return timeout > ~uint64_t(0) - now ? ~uint64_t(0) : now + timeout;
}
static_assert(poll_deadline(123, ~uint64_t(0) - 1) == ~uint64_t(0));
static_assert(poll_deadline(123, 456) == 579);

void unlink_poller(PollWaiter& waiter) { // g_poll_lock held
    for (PollWaiter** p = &g_pollers; *p; p = &(*p)->next) {
        if (*p == &waiter) { *p = waiter.next; return; }
    }
    panic("vfs: missing poll subscription");
}

}  // namespace

uint32_t poll(File* f, uint32_t wanted) {
    if (!f) return 0;
    Node* n = f->node;
    uint32_t r;
    if (n->type == Type::Device && n->per_open_ops) {
        // The retained File pins its own context and the immutable Node.
        // A version-only/control-only object has no inherent readiness.
        // Never fall through to legacy node-context/default readiness.
        r = n->per_open_poll && f->per_open_context ? n->per_open_poll(f->per_open_context, f->flags) : 0;
    } else if (n->type == Type::Device && n->ops->poll) r = n->ops->poll(n->context, f->flags);
    else r = kPollIn | kPollOut;  // preserve legacy default readiness
    if (!(f->flags & kRead)) r &= ~kPollIn;
    if (!(f->flags & kWrite)) r &= ~kPollOut;
    return r & (wanted | kPollHup);
}

void notify() {
    sync::ScopedLock guard(g_poll_lock);
    ++g_poll_revision;
    for (PollWaiter* w = g_pollers; w; w = w->next) w->wake.signal();
}

uint64_t poll_revision() {
    sync::ScopedLock guard(g_poll_lock);
    return g_poll_revision;
}

int64_t wait_poll_change(uint64_t observed, uint64_t timeout_ms) {
    PollWaiter w{};
    {
        sync::ScopedLock guard(g_poll_lock);
        if (g_poll_revision != observed) return 1;
        if (!timeout_ms) return 0;
        w.next = g_pollers;
        g_pollers = &w;
    }
    int64_t result;
    if (timeout_ms == ~0ull) result = w.wake.wait_interruptible() ? 1 : kErrInterrupted;
    else {
        int status = w.wake.wait_for(timeout_ms);
        result = status < 0 ? kErrInterrupted : status ? 1 : 0;
    }
    {
        sync::ScopedLock guard(g_poll_lock);
        if (!result && g_poll_revision != observed) result = 1;
        unlink_poller(w);
    }
    return result;
}

int64_t poll_wait(File* const* files, const uint32_t* wanted, uint32_t* ready, uint32_t count, uint64_t timeout_ms) {
    PollWaiter w{};
    {
        sync::ScopedLock guard(g_poll_lock);
        w.next = g_pollers;
        g_pollers = &w;
    }
    // A timer-derived relative timeout can be very large. Saturate the
    // absolute deadline instead of wrapping, while keeping an explicitly
    // finite request distinct from the no-deadline sentinel.
    const bool infinite = timeout_ms == ~0ull;
    const uint64_t until = poll_deadline(time::uptime_ms(), timeout_ms);
    int64_t result = 0;
    for (;;) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; ++i) {
            ready[i] = poll(files[i], wanted[i]);
            if (ready[i]) ++n;
        }
        if (n || timeout_ms == 0) {
            result = n;
            break;
        }
        if (sched::killed()) {
            result = kErrInterrupted;
            break;
        }
        if (infinite) {
            if (!w.wake.wait_interruptible()) {
                result = kErrInterrupted;
                break;
            }
            continue;
        }
        uint64_t now = time::uptime_ms();
        uint64_t left = now < until ? until - now : 0;
        uint64_t slice = left > kPollWaitSliceMs ? kPollWaitSliceMs : left;
        int got = slice ? w.wake.wait_for(slice) : 0;
        if (got < 0) {
            result = kErrInterrupted;
            break;
        }
        if (got == 0) {
            // A slice is only a bounded scheduler wait, NOT completion of
            // the original poll timeout. Recheck real readiness/deadline.
            // Preserve the existing pre-scheduler immediate final scan.
            if (sched::running() && sched::current() && time::uptime_ms() < until) continue;
            for (uint32_t i = 0; i < count; ++i) {  // one last look
                ready[i] = poll(files[i], wanted[i]);
                if (ready[i]) ++result;
            }
            break;
        }
    }
    sync::ScopedLock guard(g_poll_lock);
    unlink_poller(w);
    return result;
}

int64_t map(File* f, uint64_t offset, uint64_t& phys, bool& write_combining) {
    phys = ~uint64_t(0);
    write_combining = false;
    if (!f || f->node->type != Type::Device) return kErrNotSupported;
    if (f->node->per_open_ops) {
        const auto& view = f->ram_view;
        if (!view.source) return kErrNotSupported;
        if ((offset & (pmm::kPageSize - 1)) || offset >= view.extent) return kErrBadArgument;
        if (!mapping_active(f) || !(view.rights & kRead)) return kErrAccess;
        // Only the exact retained ordinary RAM backend, never recursive
        // per-open dispatch, aperture/physical-input callbacks or WC.
        File* backend = view.source;
        if (backend->node->type != Type::Device || backend->node->per_open_ops ||
            !backend->node->ops || !backend->node->ops->map ||
            !(backend->flags & kRead) || offset > ~uint64_t(0) - view.offset) return kErrIo;
        uint64_t frame = ~uint64_t(0);
        bool wc = false;
        const int64_t e = backend->node->ops->map(backend->node->context, view.offset + offset, frame, wc);
        if (e) return e < 0 ? e : kErrIo;
        if (wc || !frame || frame == ~uint64_t(0) || (frame & (pmm::kPageSize - 1))) return kErrIo;
        phys = frame;
        return 0;
    }
    if (!f->node->ops || !f->node->ops->map) return kErrNotSupported;
    if (offset & (pmm::kPageSize - 1)) return kErrBadArgument;
    if (!mapping_active(f) || !(f->flags & kRead)) return kErrAccess;
    int64_t result = f->node->ops->map(f->node->context, offset, phys, write_combining);
    // The native PMM never allocates frame zero; real framebuffer pages
    // likewise cannot begin there. Neither an untouched output nor PA 0
    // is a valid backing page from the current DeviceOps providers.
    return result == 0 && (!phys || phys == ~uint64_t(0)) ? kErrIo : result;
}

int64_t control(File* f, uint64_t request, uint64_t arg) {
    if (!f || f->node->type != Type::Device) return kErrNotSupported;
    if (auto* per_open = f->node->per_open_ops) {
        if (!per_open->control || !f->per_open_context) return kErrNotSupported;
        return per_open->control(f->per_open_context, f->flags, request, arg);
    }
    if (!f->node->ops->control) return kErrNotSupported;
    return f->node->ops->control(f->node->context, f->flags, request, arg);
}

int64_t pipe(File*& read_end, File*& write_end) {
    read_end = write_end = nullptr;
    auto* p = static_cast<Pipe*>(heap::alloc_zeroed(sizeof(Pipe)));
    uint8_t* data = static_cast<uint8_t*>(heap::alloc(kPipeSize));
    if (!p || !data) {
        heap::free(p);
        heap::free(data);
        return kErrNoMemory;
    }
    p->data = data;
    p->readers = p->writers = 1;
    Locked guard;
    Node* n = new_node("pipe", 4, Type::Device);  // anonymous: never linked into the tree
    if (!n) {
        pipe_release(p);
        return kErrNoMemory;
    }
    n->ops = &kPipeOps;
    n->context = p;
    read_end = new_file(n, kRead);
    write_end = new_file(n, kWrite);
    if (!read_end || !write_end) {  // undo without the close callbacks (nothing waits yet)
        if (read_end) { --n->refs; --g_open_files; heap::free(read_end); }
        if (write_end) { --n->refs; --g_open_files; heap::free(write_end); }
        read_end = write_end = nullptr;
        release(n);
        return kErrNoMemory;
    }
    release(n);  // the creation reference: the two open files keep it alive
    return 0;
}

// ---------------------------------------------------------------- names

int64_t stat(const char* path, Stat& out) {
    Locked guard;
    Node* n;
    int64_t e = walk(path, n);
    if (e < 0) return e;
    fill_stat(n, out);
    return 0;
}

int64_t mkdir(const char* path) {
    g_lock.lock();
    Node* dir;
    char name[kMaxName + 1];
    int64_t e = walk_parent(path, dir, name);
    if (e == 0 && in_owned_ancestry(dir)) e = kErrAccess;
    if (e == 0 && child(dir, name, uint32_t(str::length(name)))) e = kErrExists;
    if (e < 0 || !dir->fs_ops) {
        Node* n;
        if (e == 0) e = make(dir, name, Type::Directory, n);
        g_lock.unlock();
        return e;
    }
    ++dir->refs;
    g_lock.unlock();
    Node* n = nullptr;
    e = dir->fs_ops->create(dir->fs, dir, name, Type::Directory, n);
    if (e == 0) node_release(n);
    node_release(dir);
    return e;
}

int64_t remove(const char* path) {
    g_lock.lock();
    Node* n;
    int64_t e = walk(path, n);
    if (e == 0 && (n == g_root || !n->parent || n->mount_root)) e = kErrBusy;
    if (e == 0) e = protected_mutation(n);
    if (e == 0 && n->type == Type::Directory && n->children) e = kErrNotEmpty;
    if (e < 0 || !n->fs_ops) {
        if (e == 0) {
            detach(n);
            release(n);
        }
        g_lock.unlock();
        return e;
    }
    // On a volume the clusters go at once, so an open file (or a working directory) keeps it busy.
    if (n->refs > 1) {
        g_lock.unlock();
        return kErrBusy;
    }
    ++n->refs;
    g_lock.unlock();
    e = n->fs_ops->remove(n->fs, n);
    node_release(n);
    return e;
}

int64_t rename(const char* from, const char* to) {
    g_lock.lock();
    Node* n;
    Node* dir = nullptr;
    char name[kMaxName + 1];
    Node* target = nullptr;
    int64_t e = walk(from, n);
    if (e == 0 && (n == g_root || !n->parent || n->mount_root)) e = kErrBusy;
    if (e == 0) e = protected_mutation(n);
    if (e == 0) e = walk_parent(to, dir, name);
    if (e == 0 && !dir->linked) e = kErrNotFound;
    if (e == 0 && in_owned_ancestry(dir)) e = kErrAccess;
    if (e == 0) {
        for (Node* d = dir; d; d = d->parent)  // a directory cannot move into itself
            if (d == n) e = kErrBusy;
    }
    if (e == 0) target = child(dir, name, uint32_t(str::length(name)));
    if (e == 0 && target) e = protected_mutation(target);
    if (e == 0 && target == n) {
        g_lock.unlock();
        return 0;
    }
    if (e == 0 && (n->fs_ops != dir->fs_ops || n->fs != dir->fs)) e = kErrNotSupported;  // across volumes: copy instead
    if (e == 0 && target) {
        if (target->type == Type::Directory && n->type != Type::Directory) e = kErrIsDirectory;
        else if (target->type != Type::Directory && n->type == Type::Directory) e = kErrNotDirectory;
        else if (target->type == Type::Directory && target->children) e = kErrNotEmpty;
        else if (target->mount_root) e = kErrBusy;
        else if (n->fs_ops && target->refs > 1) e = kErrBusy;
    }
    if (e < 0 || !n->fs_ops) {
        if (e == 0) {
            if (target) {
                detach(target);
                release(target);
            }
            detach(n);
            str::copy(n->name, name, sizeof(n->name));
            attach(dir, n);
        }
        g_lock.unlock();
        return e;
    }
    ++n->refs;
    ++dir->refs;
    if (target) ++target->refs;
    g_lock.unlock();
    if (target) {  // replacing a file: remove the old one first
        e = n->fs_ops->remove(n->fs, target);
        node_release(target);
    }
    if (e == 0) e = n->fs_ops->rename(n->fs, n, dir, name);
    node_release(dir);
    node_release(n);
    return e;
}

int64_t create_device(const char* path, const DeviceOps* ops, void* context) {
    if (!ops) return kErrBadArgument;
    Locked guard;
    Node* dir;
    char name[kMaxName + 1];
    int64_t e = walk_parent(path, dir, name);
    if (e < 0) return e;
    if (in_owned_ancestry(dir)) return kErrAccess;
    if (child(dir, name, uint32_t(str::length(name)))) return kErrExists;
    return make_device_locked(dir, name, ops, context) ? 0 : kErrNoMemory;
}

int64_t create_per_open_device(const char* path, const PerOpenDeviceOps* ops, void* node_context) {
    if (!ops || !ops->open || !ops->close) return kErrBadArgument;
    Locked guard;
    Node* dir;
    char name[kMaxName + 1];
    int64_t e = walk_parent(path, dir, name);
    if (e < 0) return e;
    if (in_owned_ancestry(dir)) return kErrAccess;
    if (child(dir, name, uint32_t(str::length(name)))) return kErrExists;
    // The fallback table is deliberately empty. No node-control path or
    // physical mapping is reachable for the per-open device.
    Node* n = make_device_locked(dir, name, &kNoOps, node_context);
    if (!n) return kErrNoMemory;
    n->per_open_ops = ops;
    return 0;
}

namespace {

// Permanent native metadata backend. A copied payload can outlive
// unregistration or a failed load of the signed module that supplied it.
// Neither its operations nor its data/path storage refer to module code.
constexpr uint64_t kOwnedMetadataMax = 64 * 1024;
struct OwnedMetadata {
    uint64_t size;
    uint32_t generation;
    char path[kMaxPath];
    // Immutable bytes are stored directly after this header.
    const uint8_t* bytes() const { return reinterpret_cast<const uint8_t*>(this + 1); }
};

int64_t metadata_open(void*, uint32_t flags) {
    return (flags & kRead) && !(flags & kWrite) ? 0 : kErrAccess;
}
int64_t metadata_read(void* context, uint64_t offset, void* buffer, uint64_t length) {
    auto* m = static_cast<const OwnedMetadata*>(context);
    if (offset >= m->size || !length) return 0;
    uint64_t count = m->size - offset;
    if (count > length) count = length;
    mem::copy(buffer, m->bytes() + offset, count);
    return int64_t(count);
}
uint64_t metadata_size(void* context) {
    return static_cast<const OwnedMetadata*>(context)->size;
}
void metadata_release(void* context) { heap::free(context); }

const DeviceOps kOwnedMetadataOps{
    metadata_read, nullptr, metadata_size, nullptr, metadata_release,
    metadata_open, nullptr, nullptr, nullptr
};

// Owned creation is distinct from ordinary make(). In particular, do not
// adopt an existing unowned directory or file just because its path matches.
int64_t create_owned(const char* path, Type type, const DeviceOps* ops, void* context,
                     const void* owner, uint32_t& generation, OwnedMetadata* metadata = nullptr,
                     const PerOpenDeviceOps* per_open = nullptr, PerOpenPoll readiness = nullptr) {
    generation = 0;
    if (!owner || (type != Type::Directory && (type != Type::Device || !ops)) ||
        (readiness && !per_open) ||
        (per_open && (type != Type::Device || ops != &kNoOps || metadata || !per_open->open || !per_open->close)))
        return kErrBadArgument;
    Locked guard;
    if (int64_t e = canonical_owned_path(path)) return e;
    Node* dir;
    char name[kMaxName + 1];
    int64_t e = walk_parent(path, dir, name);
    if (e < 0) return e;
    if ((e = owned_ancestry(dir, owner)) < 0) return e;
    if (per_open) {
        // This distinct endpoint type may be linked only directly under
        // the real canonical shared, unowned ramfs /dev directory.
        // Other /dev siblings still have no owned ancestry of their own.
        if (dir->owner_cookie || dir->parent != g_root || dir != child(g_root, "dev", 3)) return kErrAccess;
    } else if (type == Type::Device && dir->owner_cookie != owner) return kErrAccess;
    if (child(dir, name, uint32_t(str::length(name)))) return kErrExists;
    if (g_next_owned_generation > 0xffffffffull) return kErrLimit;
    Node* n = new_node(name, uint32_t(str::length(name)), type);
    if (!n) return kErrNoMemory;
    n->owner_cookie = owner;
    n->owner_generation = uint32_t(g_next_owned_generation++);
    n->owned_subtree = 1;
    n->ops = ops;
    n->per_open_ops = per_open;
    n->per_open_poll = readiness;
    n->context = context;
    // Set the payload's generation before publication, under the same
    // namespace lock. A racing open never observes an unbound identity.
    if (metadata) metadata->generation = n->owner_generation;
    attach(dir, n);
    for (Node* a = dir; a; a = a->parent) ++a->owned_subtree;
    generation = n->owner_generation;
    return 0;
}

// Exact canonical path, cookie and generation checked in a single namespace
// transaction. The caller already holds g_lock.
int64_t lookup_owned(const char* path, const void* owner, uint32_t generation, Node*& n) {
    if (!owner || !generation) return kErrBadArgument;
    if (int64_t e = canonical_owned_path(path)) return e;
    int64_t e = walk(path, n);
    if (e < 0) return e;
    if (n->owner_cookie != owner) return kErrAccess;
    if (n->owner_generation != generation) return kErrNotFound;
    return owned_ancestry(n, owner);
}

bool owned_metadata_matches(File* file, const void* owner) {
    if (!file || !owner) return false;
    Locked guard;
    Node* n = file->node;
    if (!(file->flags & kRead) || (file->flags & kWrite) ||
        n->type != Type::Device || n->ops != &kOwnedMetadataOps ||
        n->owner_cookie != owner || !n->linked || !n->parent)
        return false;
    auto* m = static_cast<const OwnedMetadata*>(n->context);
    Node* live = nullptr;
    // The open File pins n. Resolve the immutable canonical name and
    // generation under g_lock, then require that precise live node, not
    // just a path or cookie that happens to match a recreated file.
    return m && m->generation == n->owner_generation &&
        lookup_owned(m->path, owner, m->generation, live) == 0 && live == n;
}

} // namespace

int64_t mkdir_owned(const char* path, const void* owner, uint32_t& generation) {
    return create_owned(path, Type::Directory, nullptr, nullptr, owner, generation);
}

int64_t create_owned_device(const char* path, const DeviceOps* ops, void* context,
                            const void* owner, uint32_t& generation) {
    return create_owned(path, Type::Device, ops, context, owner, generation);
}

int64_t create_owned_per_open_device(const char* path, const PerOpenDeviceOps* ops, void* node_context,
                                     const void* owner, uint32_t& generation) {
    generation = 0;
    if (!ops || !ops->open || !ops->close) return kErrBadArgument;
    return create_owned(path, Type::Device, &kNoOps, node_context, owner, generation, nullptr, ops);
}

int64_t create_owned_per_open_poll_device(const char* path, const PerOpenDeviceOps* ops, PerOpenPoll readiness,
                                          void* node_context, const void* owner, uint32_t& generation) {
    generation = 0;
    if (!ops || !ops->open || !ops->close || !readiness) return kErrBadArgument;
    return create_owned(path, Type::Device, &kNoOps, node_context, owner, generation, nullptr, ops, readiness);
}

int64_t check_owned_per_open(File* file, const char* path, const PerOpenDeviceOps* ops,
                             const void* owner, uint32_t generation) {
    if (!file || !ops) return kErrBadFd;
    Locked guard;
    Node* n;
    int64_t e = lookup_owned(path, owner, generation, n);
    if (e < 0) return e;
    return n == file->node && n->type == Type::Device && n->per_open_ops == ops && file->per_open_context
        ? 0 : kErrBadFd;
}

int64_t create_owned_metadata(const char* path, const void* bytes, uint64_t size,
                              const void* owner, uint32_t& generation) {
    generation = 0;
    if (!owner || (size && !bytes)) return kErrBadArgument;
    if (int64_t e = canonical_owned_path(path)) return e;
    if (size > kOwnedMetadataMax) return kErrLimit;
    // Caller supplies valid kernel bytes, never a userspace pointer. Copy
    // them before publishing the node; future reads use only kernel memory.
    auto* m = static_cast<OwnedMetadata*>(heap::alloc(sizeof(OwnedMetadata) + size));
    if (!m) return kErrNoMemory;
    m->size = size;
    m->generation = 0;
    str::copy(m->path, path, sizeof(m->path));
    if (size) mem::copy(m + 1, bytes, size);
    int64_t e = create_owned(m->path, Type::Device, &kOwnedMetadataOps, m,
                             owner, generation, m);
    if (e < 0) heap::free(m);
    return e;
}

int64_t check_owned_metadata_fd(uint64_t fd, const void* owner) {
    auto* p = proc::fd_current();
    if (!p || !owner || fd >= proc::kMaxFiles) return kErrBadFd;
    File* file;
    {
        // Acquire an actual open file reference while its current-process
        // fd slot is locked. The slot may be closed/reused after this.
        sync::ScopedLock guard(p->lock);
        file = try_dup(p->files[fd]);
    }
    if (!file) return kErrBadFd;
    bool valid = owned_metadata_matches(file, owner);
    close(file); // release only our temporary ref; never the caller's fd
    return valid ? 0 : kErrBadFd;
}

int64_t check_owned(const char* path, const void* owner, uint32_t generation) {
    Locked guard;
    Node* n;
    return lookup_owned(path, owner, generation, n);
}

int64_t remove_owned(const char* path, const void* owner, uint32_t generation) {
    Locked guard;
    Node* n;
    int64_t e = lookup_owned(path, owner, generation, n);
    if (e < 0) return e;
    if (!n->parent || n == g_root || n->mount_root) return kErrBusy;
    if (n->type == Type::Directory && n->children) return kErrNotEmpty;
    // Loadable per-open callbacks cannot remain reachable after a successful
    // owner removal. A File pins its node through the last close callback;
    // open() also retains it before dropping g_lock to invoke open. Reject
    // either; no future lookup can acquire a ref after detach under g_lock.
    if (n->per_open_ops && n->refs != 1) return kErrBusy;
    if (n->owned_subtree != 1) return kErrIo;
    // A stale or unexpected invariant error must not partially adjust the
    // ancestor counts. Validate the whole chain before unlinking.
    for (Node* a = n; a; a = a->parent)
        if (!a->owned_subtree) return kErrIo;
    for (Node* a = n; a; a = a->parent) --a->owned_subtree;
    detach(n);
    release(n); // drop tree ref only: open/duplicated/mapped refs still own the node and context
    return 0;
}

namespace {

// Integration-boot fixture. This is a real VFS device with an immutable
// test byte, not a fabricated hardware/capability endpoint.
struct OwnedFixture {
    uint32_t refs, closes, releases;
    uint8_t value;
};

void fixture_put(OwnedFixture* f) {
    if (f && __atomic_sub_fetch(&f->refs, 1u, __ATOMIC_ACQ_REL) == 0) heap::free(f);
}
int64_t fixture_read(void* context, uint64_t, void* out, uint64_t n) {
    if (!n) return 0;
    *static_cast<uint8_t*>(out) = static_cast<OwnedFixture*>(context)->value;
    return 1;
}
void fixture_close(void* context, uint32_t) {
    auto* f = static_cast<OwnedFixture*>(context);
    __atomic_add_fetch(&f->closes, 1u, __ATOMIC_RELEASE);
}
void fixture_release(void* context) {
    auto* f = static_cast<OwnedFixture*>(context);
    __atomic_add_fetch(&f->releases, 1u, __ATOMIC_RELEASE);
    fixture_put(f); // the node's reference
}
const DeviceOps kOwnedFixtureOps{
    fixture_read, nullptr, nullptr, fixture_close, fixture_release,
    nullptr, nullptr, nullptr, nullptr
};

bool fixture_create(const char* path, const void* owner, uint8_t value,
                    OwnedFixture*& f, uint32_t& generation) {
    f = static_cast<OwnedFixture*>(heap::alloc_zeroed(sizeof(OwnedFixture)));
    if (!f) return false;
    f->refs = 2; // test and proposed node refs
    f->value = value;
    if (create_owned_device(path, &kOwnedFixtureOps, f, owner, generation) == 0) return true;
    fixture_put(f); // node was never published, caller still owns one ref
    return false;
}
bool fixture_byte(File* f, uint8_t expected) {
    uint8_t byte = 0;
    return read(f, &byte, sizeof(byte)) == 1 && byte == expected;
}

bool metadata_bytes(File* file, const uint8_t* expected, uint64_t size) {
    uint8_t bytes[16] = {};
    uint8_t tail = 0;
    return size <= sizeof(bytes) && seek(file, 0, kSeekSet) == 0 &&
           read(file, bytes, size) == int64_t(size) &&
           mem::compare(bytes, expected, size) == 0 &&
           read(file, &tail, 1) == 0;
}

bool immutable_metadata_check(const char* path, const void* owner, const void* other_owner) {
    constexpr uint8_t old_payload[] = {'o','l','d','\n'};
    constexpr uint8_t new_payload[] = {'n','e','w','\n'};
    uint8_t source[sizeof(old_payload)];
    mem::copy(source, old_payload, sizeof(source));
    uint32_t old_id = 0, new_id = 0;
    File *old = nullptr, *fresh = nullptr, *bad = nullptr;
    bool ok = [&]() {
        uint32_t rejected = ~0u;
        if (create_owned_metadata(path, source, kOwnedMetadataMax + 1, owner, rejected) != kErrLimit ||
            rejected != 0 ||
            create_owned_metadata(path, source, sizeof(source), owner, old_id) != 0)
            return false;
        // The caller's source buffer can go away/change immediately.
        mem::set(source, 0xff, sizeof(source));
        Stat st{};
        if (stat(path, st) != 0 || st.type != Type::Device ||
            st.size != sizeof(old_payload) ||
            open(path, kWrite, bad) != kErrAccess ||
            open(path, kRead | kWrite | kTruncate, bad) != kErrAccess ||
            open(path, kRead, old) != 0 ||
            !owned_metadata_matches(old, owner) || owned_metadata_matches(old, other_owner) ||
            !metadata_bytes(old, old_payload, sizeof(old_payload)) ||
            write(old, source, sizeof(source)) != kErrAccess ||
            truncate(old, 0) != kErrAccess)
            return false;

        uint32_t stale = old_id;
        if (remove_owned(path, owner, old_id) != 0) return false;
        old_id = 0;
        if (owned_metadata_matches(old, owner) ||
            !metadata_bytes(old, old_payload, sizeof(old_payload)) ||
            create_owned_metadata(path, new_payload, sizeof(new_payload), owner, new_id) != 0 ||
            new_id == stale ||
            remove_owned(path, owner, stale) != kErrNotFound ||
            open(path, kRead, fresh) != 0)
            return false;
        // Both opens have native kernel storage but only the new linked
        // generation qualifies for the exact typed identity check.
        return !owned_metadata_matches(old, owner) &&
               owned_metadata_matches(fresh, owner) &&
               metadata_bytes(old, old_payload, sizeof(old_payload)) &&
               metadata_bytes(fresh, new_payload, sizeof(new_payload)) &&
               check_owned_metadata_fd(~0ull, owner) == kErrBadFd;
    }();
    close(bad);
    close(old);
    close(fresh);
    bool clean = true;
    if (old_id) clean &= remove_owned(path, owner, old_id) == 0;
    if (new_id) clean &= remove_owned(path, owner, new_id) == 0;
    return ok && clean;
}

// Permanent native fixture callbacks, never module code. Even if an
// unexpected external File keeps the test node busy, its actual callback
// context stays valid; failure cannot leave an unloadable module pointer.
uint32_t owned_open_fixture_live;
int64_t owned_open_fixture_open(void*, uint32_t flags, void*& state) {
    state = nullptr;
    if (!(flags & kRead) || (flags & kWrite)) return kErrAccess;
    state = heap::alloc_zeroed(1);
    if (!state) return kErrNoMemory;
    __atomic_add_fetch(&owned_open_fixture_live, 1u, __ATOMIC_RELAXED);
    return 0;
}
void owned_open_fixture_close(void* state, uint32_t) {
    heap::free(state);
    __atomic_sub_fetch(&owned_open_fixture_live, 1u, __ATOMIC_RELAXED);
}
// Harmless test-local pending state consumed by control, not an RM/GPU
// event. These callbacks always operate on a single real File context.
constexpr uint64_t kFixtureSetPending = 1, kFixtureTakePending = 2;
int64_t owned_open_fixture_control(void* state, uint32_t, uint64_t request, uint64_t arg) {
    auto* pending = static_cast<uint8_t*>(state);
    if (request == kFixtureSetPending && arg <= 1) {
        if (__atomic_exchange_n(pending, uint8_t(arg), __ATOMIC_ACQ_REL) != arg) notify();
        return 0;
    }
    if (request == kFixtureTakePending && !arg) {
        const uint8_t value = __atomic_exchange_n(pending, uint8_t(0), __ATOMIC_ACQ_REL);
        if (value) notify();
        return value;
    }
    return kErrBadArgument;
}
uint32_t owned_open_fixture_poll(void* state, uint32_t) {
    return __atomic_load_n(static_cast<uint8_t*>(state), __ATOMIC_ACQUIRE) ? kPollIn : 0;
}
const PerOpenDeviceOps kOwnedOpenFixtureOps{owned_open_fixture_open, owned_open_fixture_close, owned_open_fixture_control};

bool owned_per_open_check() {
    constexpr char probe[] = "/dev/.neko-owned-open-check";
    constexpr char sibling[] = "/dev/.neko-owned-open-sibling";
    static uint8_t owner, other_owner;
    uint32_t id = 0, rejected = 0;
    File *anonymous = nullptr, *private_poll = nullptr, *a = nullptr, *b = nullptr, *alias = nullptr,
         *bad = nullptr, *plain = nullptr;
    FileWatch watch{};
    bool sibling_created = false;
    const auto live = [] { return __atomic_load_n(&owned_open_fixture_live, __ATOMIC_ACQUIRE); };
    uint32_t before = live();
    bool ok = [&]() {
        // Identical open admission/rollback without publishing any node.
        if (open_per_open_object(&kOwnedOpenFixtureOps, nullptr, kWrite, bad) != kErrAccess || bad || live() != before ||
            open_per_open_object(&kOwnedOpenFixtureOps, nullptr, kRead, anonymous) != 0 || live() != before + 1)
            return false;
        // The old control-only type does not report default byte-stream
        // readiness, even when its own control state changes. The new
        // anonymous API binds a genuine per-File readiness callback.
        if (supports_poll_events(anonymous) || poll(anonymous, kPollIn | kPollOut) ||
            control(anonymous, kFixtureSetPending, 1) != 0 || poll(anonymous, kPollIn | kPollOut) ||
            control(anonymous, kFixtureTakePending, 0) != 1 ||
            open_per_open_poll_object(&kOwnedOpenFixtureOps, nullptr, nullptr, kRead, bad) != kErrBadArgument || bad ||
            open_per_open_poll_object(&kOwnedOpenFixtureOps, owned_open_fixture_poll, nullptr, kWrite, bad) != kErrAccess || bad ||
            open_per_open_poll_object(&kOwnedOpenFixtureOps, owned_open_fixture_poll, nullptr, kRead, private_poll) != 0 ||
            live() != before + 2 || !supports_poll_events(private_poll) || poll(private_poll, kPollIn | kPollOut))
            return false;
        uint64_t observed = poll_revision();
        if (control(private_poll, kFixtureSetPending, 1) != 0 || wait_poll_change(observed, 0) != 1 ||
            poll(private_poll, kPollIn | kPollOut) != kPollIn || poll(anonymous, kPollIn | kPollOut) != 0 ||
            control(private_poll, kFixtureTakePending, 0) != 1 || poll(private_poll, kPollIn | kPollOut))
            return false;
        close(private_poll); private_poll = nullptr;
        if (live() != before + 1 ||
            create_owned_per_open_device("/tmp/.neko-owned-open-check", &kOwnedOpenFixtureOps, nullptr,
                                        &owner, rejected) != kErrAccess || rejected ||
            create_owned_per_open_poll_device(probe, &kOwnedOpenFixtureOps, nullptr, nullptr, &owner, rejected) != kErrBadArgument || rejected ||
            create_owned_per_open_poll_device("/tmp/.neko-owned-open-check", &kOwnedOpenFixtureOps, owned_open_fixture_poll,
                                             nullptr, &owner, rejected) != kErrAccess || rejected ||
            create_owned_per_open_poll_device(probe, &kOwnedOpenFixtureOps, owned_open_fixture_poll,
                                             nullptr, &owner, id) != 0 || !id)
            return false;
        if (create_owned_per_open_device(probe, &kOwnedOpenFixtureOps, nullptr, &other_owner, rejected) != kErrExists || rejected ||
            check_owned_per_open(anonymous, probe, &kOwnedOpenFixtureOps, &owner, id) != kErrBadFd ||
            remove_owned(probe, &other_owner, id) != kErrAccess ||
            remove(probe) != kErrAccess || open(probe, kWrite, bad) != kErrAccess || bad ||
            open(probe, kRead, a) != 0 || open(probe, kRead, b) != 0 || live() != before + 3)
            return false;
        // Same protected node, independent per-open state, and a File alias
        // keeps its one shared state alive until the last release.
        void* sa = per_open_context(a, &kOwnedOpenFixtureOps);
        void* sb = per_open_context(b, &kOwnedOpenFixtureOps);
        alias = try_dup(a);
        if (!sa || !sb || sa == sb || !alias || per_open_context(alias, &kOwnedOpenFixtureOps) != sa ||
            check_owned_per_open(a, probe, &kOwnedOpenFixtureOps, &owner, id) != 0 ||
            remove_owned(probe, &owner, id) != kErrBusy) return false;
        // A watch adds no persistent File ref. The held alias and
        // temporary checked watch reference see exactly the same state;
        // the independent open of this same node remains unready.
        if (!supports_poll_events(a) || !supports_poll_events(b) ||
            poll(a, kPollIn | kPollOut) || poll(b, kPollIn | kPollOut) ||
            watch_attach(a, watch) != 0) return false;
        observed = poll_revision();
        if (control(a, kFixtureSetPending, 1) != 0 || wait_poll_change(observed, 0) != 1 ||
            poll(alias, kPollIn | kPollOut) != kPollIn ||
            poll(alias, kPollOut) || poll(b, kPollIn | kPollOut)) return false;
        close(a); a = nullptr;
        File* watched = watch_acquire(watch);
        bool watch_ok = watched == alias && poll(watched, kPollIn) == kPollIn;
        close(watched);
        if (!watch_ok || live() != before + 3 || remove_owned(probe, &owner, id) != kErrBusy) return false;
        observed = poll_revision();
        if (control(alias, kFixtureTakePending, 0) != 1 || wait_poll_change(observed, 0) != 1 ||
            poll(alias, kPollIn | kPollOut) || control(alias, kFixtureTakePending, 0) != 0)
            return false;
        close(b); b = nullptr;
        if (live() != before + 2 || remove_owned(probe, &owner, id) != kErrBusy) return false;

        // /dev stays a shared parent: ordinary unowned sibling operations
        // are still legal while the exact protected endpoint is linked.
        if (open(sibling, kRead | kWrite | kCreate | kExclusive, plain) != 0) return false;
        sibling_created = true;
        const uint8_t byte = 7;
        if (write(plain, &byte, 1) != 1) return false;
        close(plain); plain = nullptr;
        if (remove(sibling) != 0) return false;
        sibling_created = false;
        close(alias); alias = nullptr;
        if (live() != before + 1 || watch_attached(watch) || remove_owned(probe, &owner, id) != 0) return false;
        uint32_t stale = id; id = 0;
        Stat st{};
        if (stat(probe, st) != kErrNotFound || remove_owned(probe, &owner, stale) != kErrNotFound) return false;
        close(anonymous); anonymous = nullptr;
        return live() == before;
    }();
    close(plain); close(a); close(b); close(alias); close(bad); close(anonymous); close(private_poll);
    watch_detach(watch);
    bool clean = true;
    if (sibling_created) clean &= remove(sibling) == 0;
    if (id) clean &= remove_owned(probe, &owner, id) == 0;
    const bool passed = ok && clean && live() == before;
    if (passed) term::write("[vfs] typed per-open poll state, notification, weak watch and last-close verified; no implicit readiness\n");
    return passed;
}

} // namespace

bool owned_namespace_check() {
    // Only the integration boot calls this, before userspace. Never adopt
    // a pre-existing name or overwrite another fixture/user file.
    constexpr const char* base = "/proc/.neko-vfs-owned-check";
    constexpr const char* root = "/proc/.neko-vfs-owned-check/root";
    constexpr const char* probe = "/proc/.neko-vfs-owned-check/root/probe";
    constexpr const char* alias_path = "/proc/.neko-vfs-owned-check//root/probe";
    constexpr const char* wrong = "/proc/.neko-vfs-owned-check/root/other-owner";
    constexpr const char* plain = "/proc/.neko-vfs-owned-check/plain";
    constexpr const char* renamed = "/proc/.neko-vfs-owned-check/renamed";
    constexpr const char* denied = "/proc/.neko-vfs-owned-check/root/denied";
    constexpr const char* moved = "/proc/.neko-vfs-owned-check-moved";
    static uint8_t cookie, other_cookie;

    Stat st{};
    if (stat(moved, st) != kErrNotFound || mkdir(base) != 0) return false;
    uint32_t root_id = 0, old_id = 0, new_id = 0, wrong_id = 0;
    OwnedFixture *old_state = nullptr, *new_state = nullptr;
    File *f = nullptr, *alias = nullptr, *fresh = nullptr, *regular = nullptr;
    bool base_moved = false, plain_exists = false, renamed_exists = false;
    bool ok = [&]() {
        if (mkdir_owned(root, &cookie, root_id) != 0 || !root_id) return false;
        if (check_owned(root, &other_cookie, root_id) != kErrAccess ||
            check_owned(root, &cookie, root_id + 1) != kErrNotFound ||
            mkdir_owned(wrong, &other_cookie, wrong_id) != kErrAccess ||
            mkdir(denied) != kErrAccess || remove(root) != kErrAccess ||
            remove(base) != kErrBusy)
            return false;
        int64_t e = rename(base, moved);
        if (e == 0) base_moved = true;
        if (e != kErrBusy) return false;

        // An unowned sibling below the pinned ancestor is still ordinary
        // ramfs; create/write/rename/remove must keep working.
        if (open(plain, kWrite | kCreate | kExclusive, regular) != 0) return false;
        plain_exists = true;
        const uint8_t byte = 7;
        if (write(regular, &byte, sizeof(byte)) != 1) return false;
        close(regular);
        regular = nullptr;
        if (rename(plain, renamed) != 0) return false;
        plain_exists = false;
        renamed_exists = true;
        if (remove(renamed) != 0) return false;
        renamed_exists = false;

        if (!fixture_create(probe, &cookie, 0xa3, old_state, old_id)) return false;
        if (check_owned(probe, &cookie, old_id) != 0 ||
            check_owned(alias_path, &cookie, old_id) != kErrBadArgument ||
            remove(alias_path) != kErrAccess ||
            remove_owned(probe, &other_cookie, old_id) != kErrAccess ||
            remove_owned(probe, &cookie, old_id + 1) != kErrNotFound ||
            remove_owned(root, &cookie, root_id) != kErrNotEmpty)
            return false;
        if (open(probe, kRead, f) != 0 || !fixture_byte(f, 0xa3)) return false;
        alias = dup(f);
        close(f);
        f = nullptr;
        if (__atomic_load_n(&old_state->closes, __ATOMIC_ACQUIRE)) return false;
        uint32_t stale = old_id;
        if (remove_owned(probe, &cookie, old_id) != 0) return false;
        old_id = 0;
        if (stat(probe, st) != kErrNotFound ||
            __atomic_load_n(&old_state->releases, __ATOMIC_ACQUIRE) || !fixture_byte(alias, 0xa3))
            return false;

        // Recreate the same name while the old open file holds its node.
        // The old generation cannot unlink the replacement, and the old
        // descriptor still reads the old distinct context.
        if (!fixture_create(probe, &cookie, 0x5c, new_state, new_id) ||
            new_id == stale ||
            remove_owned(probe, &cookie, stale) != kErrNotFound ||
            check_owned(probe, &cookie, new_id) != 0 ||
            open(probe, kRead, fresh) != 0 ||
            !fixture_byte(fresh, 0x5c) || !fixture_byte(alias, 0xa3))
            return false;
        close(fresh);
        fresh = nullptr;
        if (__atomic_load_n(&new_state->closes, __ATOMIC_ACQUIRE) != 1 ||
            __atomic_load_n(&new_state->releases, __ATOMIC_ACQUIRE))
            return false;
        if (remove_owned(probe, &cookie, new_id) != 0) return false;
        new_id = 0;
        close(alias);
        alias = nullptr;
        return __atomic_load_n(&new_state->releases, __ATOMIC_ACQUIRE) == 1 &&
               __atomic_load_n(&old_state->closes, __ATOMIC_ACQUIRE) == 1 &&
               __atomic_load_n(&old_state->releases, __ATOMIC_ACQUIRE) == 1 &&
               immutable_metadata_check(probe, &cookie, &other_cookie);
    }();

    // Always release our actual references and only remove owned fixture
    // nodes by their exact generation. A failure never adopts/removes
    // another actor's name. Contexts remain allocated if an unexpected
    // node or file still retains them.
    close(regular);
    close(f);
    close(alias);
    close(fresh);
    if (base_moved && rename(moved, base) != 0) {
        fixture_put(old_state);
        fixture_put(new_state);
        return false; // invariant violation; no unsafe forced deletion
    }
    bool clean = true;
    if (plain_exists) clean &= remove(plain) == 0;
    if (renamed_exists) clean &= remove(renamed) == 0;
    if (new_id) clean &= remove_owned(probe, &cookie, new_id) == 0;
    if (old_id) clean &= remove_owned(probe, &cookie, old_id) == 0;
    if (wrong_id) clean &= remove_owned(wrong, &other_cookie, wrong_id) == 0;
    if (root_id) clean &= remove_owned(root, &cookie, root_id) == 0;
    fixture_put(old_state);
    fixture_put(new_state);
    // After all owned descendants disappear, the ancestor pin must also
    // disappear; ordinary rename and remove work again.
    if (clean && rename(base, moved) == 0) clean = remove(moved) == 0;
    else {
        clean = false;
        (void)remove(base);
    }
    return ok && clean && owned_per_open_check();
}

namespace {

constexpr uint64_t kGeneratedMax = 64 * 1024;

int64_t generated_read(void* context, uint64_t offset, void* buffer, uint64_t length) {
    auto generate = reinterpret_cast<Generator>(context);
    auto* text = static_cast<uint8_t*>(heap::alloc(kGeneratedMax));
    if (!text) return kErrNoMemory;
    int64_t n = generate(text, kGeneratedMax);
    int64_t r = 0;
    if (n < 0) r = n;
    else if (offset < uint64_t(n)) {
        r = int64_t(uint64_t(n) - offset < length ? uint64_t(n) - offset : length);
        mem::copy(buffer, text + offset, uint64_t(r));
    }
    heap::free(text);
    return r;
}

uint64_t generated_size(void* context) {
    auto generate = reinterpret_cast<Generator>(context);
    auto* text = static_cast<uint8_t*>(heap::alloc(kGeneratedMax));
    if (!text) return 0;
    int64_t n = generate(text, kGeneratedMax);
    heap::free(text);
    return n > 0 ? uint64_t(n) : 0;
}

const DeviceOps kGeneratedOps = {generated_read, nullptr, generated_size, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

}  // namespace

int64_t create_generated(const char* path, Generator generate) {
    return create_device(path, &kGeneratedOps, reinterpret_cast<void*>(generate));
}

int64_t read_all(const char* path, uint8_t*& data, uint64_t max_size) {
    data = nullptr;
    File* f;
    int64_t e = open(path, kRead, f);
    if (e < 0) return e;
    Stat st;
    fstat(f, st);
    if (st.type != Type::File) {
        close(f);
        return st.type == Type::Directory ? kErrIsDirectory : kErrNotSupported;
    }
    if (st.size > max_size) {
        close(f);
        return kErrNoMemory;
    }
    auto* buffer = static_cast<uint8_t*>(heap::alloc(st.size ? st.size : 1));
    if (!buffer) {
        close(f);
        return kErrNoMemory;
    }
    int64_t got = 0;
    while (uint64_t(got) < st.size) {
        int64_t n = read(f, buffer + got, st.size - uint64_t(got));
        if (n <= 0) {
            if (n < 0) got = n;
            break;
        }
        got += n;
    }
    close(f);
    if (got < 0) {
        heap::free(buffer);
        return got;
    }
    data = buffer;
    return got;
}

// ---------------------------------------------------------------- working directory

int64_t chdir(const char* path) {
    Locked guard;
    Node* n;
    int64_t e = walk(path, n);
    if (e < 0) return e;
    if (n->type != Type::Directory) return kErrNotDirectory;
    ++n->refs;
    proc::Process* p = proc::current();
    Node*& slot = p && p->cwd ? p->cwd : g_kernel_cwd;
    Node* old = slot;
    slot = n;
    release(old);
    return 0;
}

int64_t getcwd(char* buffer, uint64_t capacity) {
    Locked guard;
    Node* n = cwd();
    if (!n->linked) return kErrNotFound;
    if (n == g_root) {
        if (capacity < 2) return kErrNameTooLong;
        buffer[0] = '/';
        buffer[1] = 0;
        return 1;
    }
    // Length first, then fill from the end.
    uint64_t length = 0;
    for (Node* d = n; d != g_root; d = d->parent) length += 1 + str::length(d->name);
    if (length + 1 > capacity) return kErrNameTooLong;
    buffer[length] = 0;
    uint64_t at = length;
    for (Node* d = n; d != g_root; d = d->parent) {
        uint64_t len = str::length(d->name);
        at -= len;
        mem::copy(buffer + at, d->name, len);
        buffer[--at] = '/';
    }
    return int64_t(length);
}

Node* cwd_retain() {
    Locked guard;
    Node* n = cwd();
    ++n->refs;
    return n;
}

void node_release(Node* n) {
    if (!n) return;
    Locked guard;
    release(n);
}

// ---------------------------------------------------------------- console

void set_console_reader(ConsoleReader reader) { __atomic_store_n(&g_console_reader, reader, __ATOMIC_RELEASE); }

File* open_console() {
    Locked guard;
    return g_console ? new_file(g_console, kRead | kWrite) : nullptr;
}

// ---------------------------------------------------------------- mounted volumes

int64_t mount(const char* path, const FsOps* ops, void* fs, const char* source, void* root_data, Node*& root) {
    Locked guard;
    Node* n;
    int64_t e = walk(path, n);
    if (e < 0) return e;
    if (n->type != Type::Directory) return kErrNotDirectory;
    if ((e = protected_mutation(n)) < 0) return e;
    if (n == g_root || n->fs_ops || n->children) return kErrBusy;  // an empty ramfs directory only
    Mount* m = nullptr;
    for (Mount& slot : g_mounts)
        if (!slot.root && !m) m = &slot;
    if (!m) return kErrLimit;
    m->root = n;
    m->ops = ops;
    m->fs = fs;
    str::copy(m->source, source ? source : "", sizeof(m->source));
    n->fs_ops = ops;
    n->fs = fs;
    n->fs_data = root_data;
    n->mount_root = true;
    ++n->refs;  // the mount's own reference
    root = n;
    return 0;
}

namespace {

bool busy_locked(Node* n, bool root) {
    if (n->refs > (root ? 2u : 1u)) return true;  // open files or working directories (root: + the mount's)
    for (Node* c = n->children; c; c = c->next)
        if (busy_locked(c, false)) return true;
    return false;
}

void drop_children_locked(Node* dir) {
    while (Node* c = dir->children) {
        drop_children_locked(c);
        detach(c);
        release(c);
    }
}

}  // namespace

int64_t unmount(const char* path) {
    Mount* m = nullptr;
    {
        Locked guard;
        Node* n;
        int64_t e = walk(path, n);
        if (e < 0) return e;
        for (Mount& slot : g_mounts)
            if (slot.root == n) m = &slot;
        if (!m) return kErrBadArgument;  // not a mount point
        if (int64_t protected_error = protected_mutation(n)) return protected_error;
        if (busy_locked(n, true)) return kErrBusy;
    }
    m->ops->sync(m->fs);
    Node* root;
    const FsOps* ops;
    void* fs;
    {
        Locked guard;
        root = m->root;
        if (int64_t protected_error = protected_mutation(root)) return protected_error;
        if (busy_locked(root, true)) return kErrBusy;  // opened while we synced
        ops = m->ops;
        fs = m->fs;
        drop_children_locked(root);
        if (root->fs_data) ops->release(fs, root->fs_data);
        root->fs_ops = nullptr;
        root->fs = nullptr;
        root->fs_data = nullptr;
        root->mount_root = false;
        m->root = nullptr;
        release(root);  // the mount's reference
    }
    ops->unmount(fs);
    return 0;
}

int64_t sync_all() {
    int64_t result = 0;
    for (Mount& m : g_mounts) {
        const FsOps* ops;
        void* fs;
        {
            Locked guard;
            if (!m.root) continue;
            ops = m.ops;
            fs = m.fs;
        }
        int64_t e = ops->sync(fs);
        if (e < 0) result = e;
    }
    return result;
}

bool mount_info(uint32_t index, MountInfo& out) {
    const FsOps* ops = nullptr;
    void* fs = nullptr;
    {
        Locked guard;
        uint32_t seen = 0;
        for (Mount& m : g_mounts) {
            if (!m.root) continue;
            if (seen++ != index) continue;
            mem::set(&out, 0, sizeof(out));
            // Path of the mount point, built from the end.
            char path[kMaxPath];
            uint64_t at = kMaxPath - 1;
            path[at] = 0;
            for (Node* d = m.root; d && d != g_root && at > 1; d = d->parent) {
                uint64_t len = str::length(d->name);
                if (len + 1 > at) break;
                at -= len;
                mem::copy(path + at, d->name, len);
                path[--at] = '/';
            }
            str::copy(reinterpret_cast<char*>(out.path), path + at, sizeof(out.path));
            str::copy(reinterpret_cast<char*>(out.source), m.source, sizeof(out.source));
            str::copy(reinterpret_cast<char*>(out.type), m.ops->type, sizeof(out.type));
            ops = m.ops;
            fs = m.fs;
            break;
        }
    }
    if (!ops) return false;
    ops->usage(fs, out.total_bytes, out.free_bytes);
    return true;
}

// ---- helpers for drivers

Node* add_node(Node* dir, const char* name, Type type, uint64_t size, void* fs_data, bool hold) {
    Locked guard;
    if (in_owned_ancestry(dir)) return nullptr;
    Node* n = new_node(name, uint32_t(str::length(name)), type);
    if (!n) return nullptr;
    n->size = size;
    n->fs_data = fs_data;
    attach(dir, n);
    if (hold) ++n->refs;
    return n;
}

void detach_node(Node* n) {
    Locked guard;
    if (!n->linked) return;
    // FsOps nodes cannot be part of owned ramfs ancestry. Do not permit a
    // mistaken kernel caller to bypass the protected namespace contract.
    if (protected_mutation(n) < 0) panic("vfs: FsOps detach of protected ramfs node");
    detach(n);
    release(n);
}

void move_node(Node* n, Node* dir, const char* name) {
    Locked guard;
    if (protected_mutation(n) < 0 || in_owned_ancestry(dir))
        panic("vfs: FsOps move into or out of protected ramfs node");
    detach(n);
    str::copy(n->name, name, sizeof(n->name));
    attach(dir, n);
}

void set_size(Node* n, uint64_t size) {
    Locked guard;
    n->size = size;
    n->modified_ms = time::uptime_ms();
}

uint64_t node_size(Node* n) {
    Locked guard;
    return n->size;
}

void* node_data(Node* n) { return n->fs_data; }

bool has_children(Node* n) {
    Locked guard;
    return n->children != nullptr;
}

bool has_child(Node* dir, const char* name) {
    Locked guard;
    return child(dir, name, uint32_t(str::length(name))) != nullptr;
}

Stats stats() {
    Locked guard;
    return Stats{g_nodes, g_open_files, g_heap_bytes, g_initrd_bytes, g_initrd_entries};
}

}  // namespace neko::vfs
