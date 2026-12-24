// Real read-only metadata, not a capability device. VFS owns each immutable
// context until the node and all open-file references have been released.
#include "../module.hpp"
#include "caps_os.h"
#include <neko/firmware_boot.hpp>

using namespace neko;

extern "C" int os_snprintf(char*, uint32_t, const char*, ...);

namespace {
constexpr char kNvidia[] = "/proc/driver/nvidia";
constexpr char kCaps[] = "/proc/driver/nvidia/capabilities";
uint8_t owner_cookie;
uint8_t foreign_cookie;
uint32_t owned_parent, previous_root, checked_root;
bool caps_path(const char* path) {
    if (!path) return false;
    const char* prefix = kCaps;
    while (*prefix && *path == *prefix) { ++path; ++prefix; }
    return !*prefix && (!*path || *path == '/');
}

bool ensure_shared_directory(const char* path) {
    vfs::Stat st{};
    int64_t r = vfs::stat(path, st);
    if (r == 0) return st.type == vfs::Type::Directory;
    if (r != proc::kErrNotFound) return false;
    r = vfs::mkdir(path);
    if (r < 0 && r != proc::kErrExists) return false;
    return vfs::stat(path, st) == 0 && st.type == vfs::Type::Directory;
}

int format_metadata(char* text, uint32_t size, uint32_t minor, uint32_t mode) {
    // Vendor's exact decimal metadata field format. The actual driver has no
    // grant/modify service; DeviceFileModify=0 expresses this native policy.
    return os_snprintf(text, size, "DeviceFileMinor: %u\nDeviceFileMode: %u\nDeviceFileModify: 0\n",
                       minor, mode);
}

bool own(const char* path, uint32_t generation) {
    return generation && vfs::check_owned(path, &owner_cookie, generation) == 0;
}

void remove_exact(const char* path, uint32_t generation) {
    if (vfs::remove_owned(path, &owner_cookie, generation) < 0)
        panic("nvidia: owned capability metadata rollback failed");
}
} // namespace

extern "C" int neko_nv_caps_vfs_begin() {
    if (owned_parent) return 0;
    // /proc and /proc/driver are shared kernel infrastructure, never adopted
    // or removed by this module. VFS pins ancestors of owned descendants.
    if (!ensure_shared_directory("/proc") || !ensure_shared_directory("/proc/driver"))
        return 0;
    vfs::Stat st{};
    int64_t r = vfs::stat(kNvidia, st);
    if (r == 0) return st.type == vfs::Type::Directory;
    if (r != proc::kErrNotFound) return 0;
    return vfs::mkdir_owned(kNvidia, &owner_cookie, owned_parent) == 0;
}
extern "C" int neko_nv_caps_vfs_end() {
    // The metadata storage and callbacks belong entirely to the kernel.
    // An in-flight stat/open or retained file after unlink may safely outlive
    // a failed signed-module load. No module code or data is dereferenced.
    if (owned_parent) {
        remove_exact(kNvidia, owned_parent);
        owned_parent = 0;
    }
    return 1;
}
extern "C" int neko_nv_caps_vfs_integration() {
    return sysinfo::integration_test_requested() ? 1 : 0;
}
extern "C" int neko_nv_caps_vfs_root_check(uint32_t generation, int populated) {
    if (!own(kCaps, generation)) return 0;
    vfs::Stat st{};
    if (vfs::stat(kCaps, st) < 0 || st.type != vfs::Type::Directory) return 0;
    // Native VFS Stat.size for a directory is its actual child count.
    // Root-only is an empty owned directory, and this check allocates no
    // File, so ordinary allocation failure during child registration can
    // still be rolled back. The current pinned system root has one MIG
    // directory and six files. Never run populated-tree's own-removal
    // rejection fixture on an empty root, which its owner may remove.
    constexpr uint64_t kSystemChildren = 7;
    if (st.size != (populated ? kSystemChildren : 0)) return 0;
    return !populated || neko_nv_caps_vfs_verify(kCaps, generation, 1, UINT32_MAX, 0);
}
extern "C" int neko_nv_caps_vfs_dir(const char* path, uint32_t* generation) {
    if (!generation || !caps_path(path)) return 0;
    if (vfs::mkdir_owned(path, &owner_cookie, *generation) < 0) return 0;
    if (str::equals(path, kCaps)) {
        // Integration-only: prove old-generation handles cannot unlink the
        // newly recreated, currently empty, actual root.
        if (sysinfo::integration_test_requested() && previous_root &&
            (*generation == previous_root ||
             vfs::check_owned(path, &owner_cookie, previous_root) >= 0 ||
             vfs::remove_owned(path, &owner_cookie, previous_root) >= 0))
            panic("nvidia: stale capability metadata generation accepted");
        previous_root = *generation;
    }
    return 1;
}
extern "C" int neko_nv_caps_vfs_file(const char* path, uint32_t minor, uint32_t mode,
                                     uint32_t* generation) {
    if (!generation || !caps_path(path)) return 0;
    char text[96];
    int n = format_metadata(text, sizeof(text), minor, mode);
    if (n < 0 || n >= int(sizeof(text))) return 0;
    // Publish an immutable kernel-owned copy. The temporary module-stack
    // buffer, and the opaque owner cookie, are never used as callbacks or
    // data pointers by open files after a rollback.
    return vfs::create_owned_metadata(path, text, uint64_t(n), &owner_cookie, *generation) == 0;
}
extern "C" int neko_nv_caps_vfs_remove(const char* path, uint32_t generation) {
    if (!caps_path(path) || !generation) return 0;
    remove_exact(path, generation);
    return 1;
}
extern "C" int neko_nv_caps_vfs_verify(const char* path, uint32_t generation, int directory,
                                       uint32_t minor, uint32_t mode) {
    if (!caps_path(path) || !own(path, generation)) return 0;
    vfs::Stat st{};
    if (vfs::stat(path, st) < 0) return 0;
    if (directory) {
        if (st.type != vfs::Type::Directory) return 0;
        if (str::equals(path, kCaps) && sysinfo::integration_test_requested() &&
            checked_root != generation) {
            // The first check is at registration before userspace can obtain
            // a descriptor. Repeated guest diagnostics do not mutate paths.
            checked_root = generation;
            uint32_t denied_generation = 0;
            bool ok = vfs::check_owned(path, &foreign_cookie, generation) < 0 &&
                      vfs::check_owned(path, &owner_cookie, generation + 1u) < 0 &&
                      vfs::check_owned("/proc/driver/nvidia//capabilities", &owner_cookie, generation) < 0 &&
                      vfs::check_owned("/proc/driver/nvidia/capabilities/.", &owner_cookie, generation) < 0;
            // Protected actual tree must reject all these mutations. If a
            // mutation succeeds, stop rather than accept an invalid namespace.
            if (vfs::mkdir_owned("/proc/driver/nvidia/capabilities/foreign-probe",
                                 &foreign_cookie, denied_generation) >= 0 ||
                vfs::remove_owned(path, &foreign_cookie, generation) >= 0 ||
                vfs::remove_owned(path, &owner_cookie, generation + 1u) >= 0 ||
                vfs::remove_owned(path, &owner_cookie, generation) >= 0 ||
                vfs::remove(path) >= 0 ||
                vfs::rename(path, "/proc/driver/nvidia/capabilities-not-owned") >= 0 ||
                vfs::rename("/proc/driver", "/proc/driver-not-owned") >= 0)
                panic("nvidia: protected capability metadata namespace mutation accepted");
            return ok;
        }
        return 1;
    }
    if (st.type != vfs::Type::Device) return 0;
    vfs::File* f = nullptr;
    if (vfs::open(path, vfs::kRead, f) < 0) return 0;
    char expected[96], actual[96];
    int size = format_metadata(expected, sizeof(expected), minor, mode);
    bool ok = size > 0 && size < int(sizeof(expected)) && st.size == uint64_t(size);
    int64_t got = vfs::read(f, actual, sizeof(actual));
    ok &= size > 0 && size < int(sizeof(expected)) && got == size &&
        mem::compare(actual, expected, uint64_t(size)) == 0;
    char tail;
    ok &= vfs::read(f, &tail, 1) == 0;
    vfs::close(f);
    f = nullptr;
    int64_t refused = vfs::open(path, vfs::kWrite, f);
    if (refused >= 0) vfs::close(f);
    return ok && refused == proc::kErrAccess;
}

extern "C" int64_t neko_nv_caps_metadata_fd(uint64_t fd) {
    // Read-only typed metadata identity, not authorization. Native VFS
    // checks the caller's descriptor against an exact live owned metadata
    // node. No module callback, capability FD issuance, or arbitrary close.
    return vfs::check_owned_metadata_fd(fd, &owner_cookie);
}
