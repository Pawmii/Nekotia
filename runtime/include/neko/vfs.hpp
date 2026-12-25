// Virtual file system (core/vfs.cpp): one tree of nodes for the whole system.
//
//   /             ramfs: files and directories live in the kernel heap
//   /bin, /etc …  unpacked from the initrd (a ustar archive the bootloader loads as a module);
//                 its files point straight into the module until the first write copies them
//   /dev          devices: console (keyboard + screen), null, zero
//   /tmp          scratch space
//
// Paths are absolute or relative to the caller's working directory (per process; kernel threads
// share one). Open files are reference counted: a removed file lives on until its last close.
// Errors are the negative neko::proc::Error values.
#pragma once

#include <neko/types.hpp>

namespace neko::vfs {

enum class Type : uint8_t { None = 0, File = 1, Directory = 2, Device = 3 };

// open() flags
constexpr uint32_t kRead = 1;
constexpr uint32_t kWrite = 2;
constexpr uint32_t kCreate = 4;     // create the file if it does not exist
constexpr uint32_t kTruncate = 8;   // empty it on open (needs kWrite)
constexpr uint32_t kAppend = 16;    // every write goes to the end
constexpr uint32_t kExclusive = 32; // with kCreate: fail with kErrExists if it is there

// seek() origins
constexpr int32_t kSeekSet = 0, kSeekCurrent = 1, kSeekEnd = 2;

constexpr uint32_t kMaxName = 63;    // bytes of one path component
constexpr uint32_t kMaxPath = 256;

struct Node;
struct File;

// Field names match sdk/Nekotia.Sdk/IO/Vfs.cs and sdk/Nekotia.User/File.cs.
struct Stat {
    Type type;
    uint8_t reserved[3];
    uint32_t id;           // node number, unique while the node exists
    uint64_t size;         // bytes (files), entries (directories)
    uint64_t created_ms;   // uptime when it was created
    uint64_t modified_ms;  // uptime of the last write
};

struct DirEntry {
    uint8_t name[kMaxName + 1];
    Type type;
    uint8_t reserved[7];
    uint64_t size;
};

// A device node: calls instead of stored bytes. Called without the VFS lock (they may block).
// With `size`, the device is seekable (a disk): reads and writes move the file offset.
// `close` runs when an open file of the device goes away (with its open flags), `release` when the
// node itself does; both are optional and must not block.
//
// The rest is optional too, for devices that are more than a byte stream:
//   open     may refuse an open (kErrBusy for an exclusive device), runs before the file exists
//   poll     readiness for poll(): kPollIn / kPollOut / kPollHup; a device without it is always ready.
//            Whoever makes a device ready calls vfs::notify() so pollers look again.
//   map      the frame behind byte `offset` (page aligned) for mmap(); `write_combining` for framebuffers
//   control  ioctl(fd, request, arg): device-specific requests, `arg` is usually a user pointer
//            (copy it with proc::copy_from_user / copy_to_user); `flags` are the file's open flags
struct DeviceOps {
    int64_t (*read)(void* context, uint64_t offset, void* buffer, uint64_t length);
    int64_t (*write)(void* context, uint64_t offset, const void* buffer, uint64_t length);
    uint64_t (*size)(void* context);
    void (*close)(void* context, uint32_t flags);
    void (*release)(void* context);
    int64_t (*open)(void* context, uint32_t flags);
    uint32_t (*poll)(void* context, uint32_t flags);
    int64_t (*map)(void* context, uint64_t offset, uint64_t& phys, bool& write_combining);
    int64_t (*control)(void* context, uint32_t flags, uint64_t request, uint64_t arg);
};

// Additive per-open control device. Unlike DeviceOps, each successful open
// transfers one initialized, non-null context to a distinct File. The
// open callback is outside the VFS lock; on error it must clean its partial
// allocations. A transferred non-null context must be safe for close even
// if subsequent File allocation fails. close is nonblocking; it runs after
// the last reference, including dup/in-flight ioctls and inherited fd refs.
// These devices have no byte-stream or implicit mapping operations. A
// separate opt-in ordinary shared-RAM view can be bound at a native open.
// Do not change legacy DeviceOps's layout or node-context semantics.
struct PerOpenDeviceOps {
    int64_t (*open)(void* node_context, uint32_t flags, void*& file_context);
    void (*close)(void* file_context, uint32_t flags);
    int64_t (*control)(void* file_context, uint32_t flags, uint64_t request, uint64_t arg);
};
// Optional readiness is registered separately, keeping the existing
// PerOpenDeviceOps layout/ABI intact. Called on the actual held File's
// context without VFS or process locks; must be nonblocking. Readiness
// may represent state consumed via control(), not necessarily a byte
// stream. A provider changing readiness calls notify(). Per-open devices
// lacking a callback report no readiness and cannot be subscribed to.
using PerOpenPoll = uint32_t (*)(void* file_context, uint32_t flags);

// Optional immutable CPU-only view of an exact ordinary native Shm or
// memfd File. The trusted native resolver supplies a borrowed live File;
// its own open context must keep it alive throughout resolution. VFS
// retains a distinct plain source reference, never a raw frame callback.
// Offset/extent must be whole pages, rights exactly the frontend's readable
// R or RW open rights, a subset of the backing File's rights. The source
// can shrink while idle; every new mapping rechecks the full extent under
// a real backing mapping lease. No nested per-open views or device memory.
struct SharedRamView {
    File* source;
    uint64_t offset, extent;
    uint32_t rights;
};
using PerOpenRamView = int64_t (*)(void* file_context, uint32_t flags, SharedRamView& out);

// poll() readiness bits (the same values as in neko/user.hpp).
constexpr uint32_t kPollIn = 1;   // read would not block (data, a connection, or the end)
constexpr uint32_t kPollOut = 2;  // write would not block
constexpr uint32_t kPollHup = 4;  // the other side is gone

void init();  // the root, /dev, /tmp, /bin, /etc; needs the heap

// Bootloader modules: a ustar archive is unpacked into /, anything else becomes /bin/NAME.
void add_module(const char* path, const void* data, uint64_t size);
// Unpacks a ustar archive below `directory`; files keep pointing into `data`. Number of entries or Error.
int64_t unpack_tar(const char* directory, const void* data, uint64_t size);

// ---- files
int64_t open(const char* path, uint32_t flags, File*& out);
inline int64_t open(const uint8_t* path, uint32_t flags, File*& out) { return open(reinterpret_cast<const char*>(path), flags, out); }
int64_t read(File* f, void* buffer, uint64_t length);         // bytes read, 0 at the end
// Positioned read of a regular file: caller holds a File reference, shared descriptor offset is untouched.
// Devices/directories deliberately do not enter this path.
int64_t read_at(File* f, uint64_t offset, void* buffer, uint64_t length);
int64_t write(File* f, const void* buffer, uint64_t length);  // bytes written
int64_t seek(File* f, int64_t offset, int32_t whence);        // new offset
int64_t truncate(File* f, uint64_t size);
int64_t fstat(File* f, Stat& out);
// Entry number `index` of an open directory: 1, 0 past the end, or an Error.
int64_t readdir(File* f, uint32_t index, DirEntry& out);
File* dup(File* f);  // checked extra ref to same open file; nullptr if invalid/saturated
// Caller must already hold a live reference, e.g. through the locked FD
// table. Never resurrect a dead File or wrap its reference count.
File* try_dup(File* f);
// A pipe: what is written to `write_end` comes out of `read_end` (64 KiB buffer). Reads block while it is
// empty and return 0 once every write end is closed; writes block while it is full and fail with
// kErrBrokenPipe once every read end is closed. Both waits end early when the caller is killed.
int64_t pipe(File*& read_end, File*& write_end);

// Sockets: open files whose reads, writes and last close go to the network stack (C#, kernel/Net).
// The stack registers its three functions once; `context` identifies the socket. The close function
// must not block (it may run while a process is being torn down).
using SocketIo = int64_t (*)(void* context, uint8_t* buffer, uint64_t length);
using SocketClose = void (*)(void* context);
using SocketPoll = uint32_t (*)(void* context);  // kPollIn | kPollOut | kPollHup ready now
void set_socket_callbacks(SocketIo read, SocketIo write, SocketClose close, SocketPoll poll);
File* open_socket(void* context);   // read + write; nullptr when out of memory
void* socket_context(File* f);      // the context of a socket file, nullptr for anything else
void close(File* f);
uint32_t flags(File* f);

// ---- devices without a name (IPC channels, shared memory…): an open file straight onto `ops`.
// nullptr when out of memory — the context is then still the caller's (ops->release does not run).
File* open_object(const char* name, const DeviceOps* ops, void* context, uint32_t flags);
// Unpublished native per-open object. Uses the identical open/last-close
// callbacks and File allocation/rollback as a named device, without any
// path or externally reachable node. Caller must close before its ops die.
int64_t open_per_open_object(const PerOpenDeviceOps* ops, void* node_context, uint32_t flags, File*& out);
// Same private allocation/rollback contract with an immutable non-null
// typed readiness callback. No user publication or additional rights.
int64_t open_per_open_poll_object(const PerOpenDeviceOps* ops, PerOpenPoll poll, void* node_context,
                                  uint32_t flags, File*& out);
// Unpublished trusted native ordinary RAM view only. Resolve once on the
// successful actual open context, outside the VFS lock. Not a named node,
// user ioctl, raw backing-address provider, or event-enabled endpoint.
int64_t open_per_open_shared_object(const PerOpenDeviceOps* ops, PerOpenRamView resolve,
                                    void* node_context, uint32_t flags, File*& out);
void* object_context(File* f, const DeviceOps* ops);  // its context when f is such an object, else nullptr

// A user mapping has its own checked File reference plus a mapping lease.
// Caller holds a live source ref. Successful retain returns the dedicated
// mapping ref (not an FD); release only AFTER all corresponding PTEs and
// checked TLB aliases are gone, or their inactive space is destroyed.
// This is backing lifetime, not permission or a device DMA mapping grant.
int64_t retain_mapping(File* source, File*& held); // ordinary legacy DeviceOps only
// Initial mapping admission: exact raw byte extent and requested R or RW.
// An opt-in view retains both Files/leases and verifies actual backing size
// after acquiring the source lease. No device callback under process locks.
int64_t prepare_mapping(File* source, uint64_t length, uint32_t rights, File*& held);
// Fork of an already committed mapping under the source mapping transaction.
// Only checked atomic refs/lease counts; no callback, allocation or sleep.
int64_t clone_mapping(File* source, File*& held);
void release_mapping(File* held);
bool mapping_active(const File* held); // factual positive count, caller already owns a ref
// Exclusive resize gate: only the exact native anonymous memfd implementation
// uses it for shrink. Cannot succeed with an in-flight, mapped or inherited
// lease. A mapping retain cannot succeed during this exclusive gate. Caller
// retains File until end; not authorization for general movable device backing.
bool begin_unmapped_resize(File* held);
void end_unmapped_resize(File* held);

// ---- readiness
// Kernel-only weak subscription to an actual open File description. This
// is NOT a retained File ref, permission, FD, or device access grant. The
// stable record must not be copied or moved while attached. Final File
// close clears all its watches before any private context can be freed.
struct FileWatch {
    FileWatch() = default;
    FileWatch(const FileWatch&) = delete;
    FileWatch& operator=(const FileWatch&) = delete;
    // VFS-private linkage; only the functions below read/write these fields.
    File* target = nullptr;
    FileWatch *previous = nullptr, *next = nullptr;
};
int64_t watch_attach(File* held, FileWatch& watch); // caller holds actual live File; bounded per File
void watch_detach(FileWatch& watch);
bool watch_attached(const FileWatch& watch);
bool watch_matches(const FileWatch& watch, File* held); // exact identity; caller holds File
File* watch_acquire(const FileWatch& watch); // temporary checked ref, release outside consumer locks
// Unlike ordinary poll's always-ready fallback for regular byte streams,
// an event subscription needs an actual existing device readiness method.
bool supports_poll_events(File* held);
// Observe before a readiness scan; wait only if no signal occurred since.
// No long-lived target File refs or missed notify between scan and wait.
uint64_t poll_revision();
int64_t wait_poll_change(uint64_t observed, uint64_t timeout_ms); // 1 change, 0 timeout, Error
uint32_t poll(File* f, uint32_t wanted);  // kPollIn | kPollOut | kPollHup now ready on f (wanted ∪ kPollHup)
// Waits until any of `count` files is ready for what `wanted[i]` asks; ready[i] gets the bits. Returns how
// many are ready, 0 after `timeout_ms` (~0 = wait for ever, 0 = just look) or kErrInterrupted.
int64_t poll_wait(File* const* files, const uint32_t* wanted, uint32_t* ready, uint32_t count, uint64_t timeout_ms);
void notify();  // something may have become ready: wake every poll_wait (callable from IRQ handlers)
int64_t map(File* f, uint64_t offset, uint64_t& phys, bool& write_combining);  // caller holds mapping lease
int64_t control(File* f, uint64_t request, uint64_t arg);                       // for ioctl

// ---- names
int64_t stat(const char* path, Stat& out);
inline int64_t stat(const uint8_t* path, Stat& out) { return stat(reinterpret_cast<const char*>(path), out); }
int64_t mkdir(const char* path);
inline int64_t mkdir(const uint8_t* path) { return mkdir(reinterpret_cast<const char*>(path)); }
int64_t remove(const char* path);  // a file, or an empty directory
inline int64_t remove(const uint8_t* path) { return remove(reinterpret_cast<const char*>(path)); }
int64_t rename(const char* from, const char* to);  // also moves between directories
inline int64_t rename(const uint8_t* from, const uint8_t* to) { return rename(reinterpret_cast<const char*>(from), reinterpret_cast<const char*>(to)); }
int64_t create_device(const char* path, const DeviceOps* ops, void* context);
int64_t create_per_open_device(const char* path, const PerOpenDeviceOps* ops, void* node_context);

// Kernel-only protected ramfs namespace. An owner cookie is a private stable
// kernel address; it is never a user capability or a permission on its own.
// Owned paths must be absolute and canonical (no empty, "." or ".." parts).
// mkdir_owned starts a root under unowned ramfs directories or extends its
// own subtree; create_owned_device requires a same-owner parent. Returned
// generation is an opaque non-recycled ID, distinct from public Stat::id.
// Ordinary creation within an owned directory and ordinary mutation of
// owned nodes or their protected ancestors are refused. Only the matching
// cookie + generation + exact canonical path may check/unlink an owned node;
// a directory must be empty. Legacy DeviceOps and permanent metadata
// keep their existing node/context references after unlink; release still
// runs at the last ref. An owned PerOpenDeviceOps endpoint instead refuses
// removal until it has no File or in-flight node refs (see below).
int64_t mkdir_owned(const char* path, const void* owner, uint32_t& generation);
int64_t create_owned_device(const char* path, const DeviceOps* ops, void* context,
                            const void* owner, uint32_t& generation);
// A protected per-open endpoint may be linked only as a direct canonical
// child of the shared unowned ramfs /dev. Neither unrelated /dev siblings
// nor their ordinary create/remove rights are changed. Publication is the
// final fallible step: no callback can be reached on a failed creation.
// Exact remove_owned refuses while any open/in-flight node reference exists.
int64_t create_owned_per_open_device(const char* path, const PerOpenDeviceOps* ops, void* node_context,
                                     const void* owner, uint32_t& generation);
// Same exact owned publication and last-reference removal rules, with a
// non-null separate per-open readiness callback bound before publication.
int64_t create_owned_per_open_poll_device(const char* path, const PerOpenDeviceOps* ops, PerOpenPoll poll,
                                          void* node_context, const void* owner, uint32_t& generation);
// Observational exact canonical identity on a caller-held File, not a
// permission/credential check. No File/owner is retained by this check.
int64_t check_owned_per_open(File* f, const char* path, const PerOpenDeviceOps* ops,
                             const void* owner, uint32_t generation);
// Immutable, seekable read-only metadata device (<=64 KiB). Copies the
// supplied kernel buffer into permanent native VFS storage. No callback,
// path string pointer, or context supplied by a loadable module is kept.
// The opaque cookie is only compared, not dereferenced.
int64_t create_owned_metadata(const char* path, const void* bytes, uint64_t size,
                              const void* owner, uint32_t& generation);
// Observational check only: pin a readable fd from the current process,
// verify exact permanent metadata type, owner, canonical path, generation
// and live node identity. Detached old opens remain readable but fail this
// check, even if that path is recreated. No fd grant, transfer, or close.
int64_t check_owned_metadata_fd(uint64_t fd, const void* owner);
int64_t check_owned(const char* path, const void* owner, uint32_t generation);
int64_t remove_owned(const char* path, const void* owner, uint32_t generation);
// Integration-boot regression only, before userspace publication: isolated
// temporary ramfs fixture, fully removed on success. Not a user syscall.
bool owned_namespace_check();
// The caller must already hold a File reference. Match the exact registered
// ops pointer, not a path or any user-provided context pointer.
void* per_open_context(File* f, const PerOpenDeviceOps* ops);
// Acquire one owned File reference from the current process's fd table, with
// exact per-open type and required access flags checked under its lock.
// On success, context is valid until the caller releases f via close(); on
// error both outputs are null. Never accepts a kernel/file pointer as fd.
int64_t acquire_current_per_open(int64_t fd, const PerOpenDeviceOps* ops, uint32_t required_flags,
                                 File*& f, void*& context);
// A generated file (/proc): every read calls `generate` to write the whole text (≤ 64 KiB) and returns
// the part at the file offset. Generators run without the VFS lock and may take other locks.
using Generator = int64_t (*)(uint8_t* buffer, uint64_t capacity);
int64_t create_generated(const char* path, Generator generate);
inline int64_t create_generated(const uint8_t* path, Generator generate) { return create_generated(reinterpret_cast<const char*>(path), generate); }

// Whole file into a fresh heap block (caller frees with heap::free). Size or Error.
int64_t read_all(const char* path, uint8_t*& data, uint64_t max_size);

// ---- working directory (of the current process; kernel threads share one)
int64_t chdir(const char* path);
inline int64_t chdir(const uint8_t* path) { return chdir(reinterpret_cast<const char*>(path)); }
int64_t getcwd(char* buffer, uint64_t capacity);  // length or Error
inline int64_t getcwd(uint8_t* buffer, uint64_t capacity) { return getcwd(reinterpret_cast<char*>(buffer), capacity); }
// For processes: a reference to the directory a new process starts in, and dropping it again.
Node* cwd_retain();
void node_release(Node* n);

// ---- the console device (/dev/console): writes go to the terminal, reads to this function
// (the keyboard line discipline in C#, kernel/Syscalls.neko). It returns bytes, 0 at end of
// input, or kErrInterrupted when the reading program is being killed.
using ConsoleReader = int64_t (*)(uint8_t* buffer, uint64_t length);
void set_console_reader(ConsoleReader reader);
File* open_console();  // a fresh open file for fds 0, 1, 2 of processes the kernel starts

// ---- mounted file systems
//
// A driver (fat.cpp) mounts a volume on an empty directory and builds the whole directory tree as
// VFS nodes at mount time (names are in memory, so path walks never touch the disk). File contents
// and every change to the tree go through FsOps, called WITHOUT the VFS lock (they do I/O) — the
// driver serialises its volume with its own mutex and updates the tree through the helpers below.
// release() runs when a node's memory goes and must not block.
struct FsOps {
    const char* type;  // "fat32"
    int64_t (*read)(void* fs, Node* n, uint64_t offset, void* buffer, uint64_t length);
    int64_t (*write)(void* fs, Node* n, uint64_t offset, const void* buffer, uint64_t length);
    int64_t (*truncate)(void* fs, Node* n, uint64_t size);
    // Creates `name` in `dir` on disk and in the tree (add_node with hold = true): out has an extra reference.
    int64_t (*create)(void* fs, Node* dir, const char* name, Type type, Node*& out);
    int64_t (*remove)(void* fs, Node* n);  // on disk, then detach_node; directories are empty
    int64_t (*rename)(void* fs, Node* n, Node* dir, const char* name);  // on disk, then move_node; `name` is free
    int64_t (*sync)(void* fs);
    void (*release)(void* fs, void* fs_data);
    void (*unmount)(void* fs);  // after a sync, once every node is gone: free the volume
    void (*usage)(void* fs, uint64_t& total_bytes, uint64_t& free_bytes);
};

// Mounts `fs` on the empty directory `dir`; root_data becomes the directory's fs_data. Out: that node.
int64_t mount(const char* dir, const FsOps* ops, void* fs, const char* source, void* root_data, Node*& root);
inline int64_t mount(const uint8_t* dir, const FsOps* ops, void* fs, const char* source, void* root_data, Node*& root) {
    return mount(reinterpret_cast<const char*>(dir), ops, fs, source, root_data, root);
}
int64_t unmount(const char* dir);  // kErrBusy while anything below it is open or a working directory
inline int64_t unmount(const uint8_t* dir) { return unmount(reinterpret_cast<const char*>(dir)); }
int64_t sync_all();                // every mounted volume

// Field names match sdk/Nekotia.Sdk/IO/Vfs.cs.
struct MountInfo {
    uint8_t path[64];
    uint8_t source[16];  // device, e.g. "vda"
    uint8_t type[8];
    uint64_t total_bytes;
    uint64_t free_bytes;
};
bool mount_info(uint32_t index, MountInfo& out);

// Tree helpers for drivers (they take the VFS lock themselves).
Node* add_node(Node* dir, const char* name, Type type, uint64_t size, void* fs_data, bool hold);
void detach_node(Node* n);
void move_node(Node* n, Node* dir, const char* name);
void set_size(Node* n, uint64_t size);
uint64_t node_size(Node* n);
void* node_data(Node* n);
bool has_children(Node* n);
bool has_child(Node* dir, const char* name);

// ---- statistics
struct Stats {
    uint64_t nodes;
    uint64_t open_files;
    uint64_t heap_bytes;      // file contents in the heap
    uint64_t initrd_bytes;    // file contents still pointing into the initrd module
    uint64_t initrd_entries;  // unpacked at boot
};
Stats stats();

}  // namespace neko::vfs
