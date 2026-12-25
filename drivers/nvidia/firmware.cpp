// GA10x firmware from the local NVIDIA 620.73.04 distribution. The signed module
// pins exact byte counts and SHA-512 digests, independently of the boot volume.
#include "../module.hpp"
#include <neko/sched.hpp>
#include "bridge.h"
#include "port.h"
#include <optional/monocypher-ed25519.h>

using namespace neko;

namespace {
struct Image {
    const char* path;
    bool gsp;
    uint32_t size;
    const char* digest;
};
constexpr Image images[] = {
    {"/lib/firmware/nvidia/620.73.04/gsp_ga10x.bin", true, 18278552,
     "\x9c\xf4\x14\x8a\xeb\x56\xb6\x32\xd6\xb5\xb1\x15\x5c\xd3\x6d\xcc"
     "\x7b\x2a\x2d\x08\xcc\x3c\x5d\x40\x6d\xc7\xb9\x66\xf1\xcc\x51\x25"
     "\xd6\xaa\x1d\x20\xc4\xc3\x88\x70\x48\xa0\x95\x9c\x4f\x3c\x4a\x2b"
     "\x72\xdc\xfb\xf8\x6e\x46\xe7\xe0\xf3\xf5\x99\xfc\x5d\xb4\xfc\x97"},
    {"/lib/firmware/nvidia/620.73.04/ucodes_ga10x.bin", false, 56128512,
     "\xbf\x5c\x38\x30\x1f\xd8\x84\x57\x63\xc3\x25\x90\x33\x34\x8d\xb4"
     "\x67\x3c\x0d\x8a\xc4\x75\x94\x93\xf1\x05\xd5\xee\xe6\x8f\xd8\x9c"
     "\x57\x0e\xd5\x58\x62\x86\x64\x1f\x5e\xf2\x87\x9a\x31\xc3\x6a\x3b"
     "\x83\xc8\x7f\x48\xe4\x92\x4c\x17\xec\xce\xd3\x30\xa2\x10\x90\xb5"},
};

void* read_image(const Image& image) {
    vfs::File* file = nullptr;
    if (vfs::open(image.path, vfs::kRead, file) < 0) return nullptr;
    vfs::Stat st{};
    uint8_t* data = nullptr;
    if (!vfs::fstat(file, st) && st.type == vfs::Type::File && st.size == image.size)
        data = static_cast<uint8_t*>(heap::alloc(image.size));
    uint32_t offset = 0;
    while (data && offset < image.size) {
        int64_t n = vfs::read(file, data + offset, image.size - offset);
        if (n <= 0) break;
        offset += uint32_t(n);
    }
    vfs::close(file);
    if (!data) return nullptr;
    if (offset == image.size) {
        uint8_t digest[64];
        crypto_sha512(digest, data, image.size);
        if (!mem::compare(digest, image.digest, sizeof(digest))) {
            if (!image.gsp) return data;
            // The portable NVIDIA ELF reader only receives the verified snapshot.
            auto bytes = neko_nv_gsp_image_size(data, image.size);
            if (bytes) {
                term::write("[nvidia] GSP version matches RM, GA10x image bytes ");
                term::write_dec(bytes);
                term::write("\n");
                return data;
            }
        }
    }
    heap::free(data);
    return nullptr;
}
// Bounded real snapshot owners. No pointer-derived handles, no cache that
// bypasses per-request validation, no firmware/device bus address creation.
constexpr uint64_t kTag = 0xb000000000000000ull;
constexpr uint64_t kIdMask = (1ull << 48) - 1;
static_assert(sizeof(void*) == sizeof(uint64_t));
enum class State : uint8_t { Empty, Loading, Live, Retiring };
struct Snapshot {
    State state;
    uint64_t token;
    const void* owner;
    const void* pci;
    const Image* image;
    const void* data;
    NekoNvAdapterRef lease; // actual moved ticket only for real Live/Retiring snapshots
};
constexpr unsigned kMaxSnapshots = 8; // bounded simultaneous private/real RM requests
Snapshot snapshots[kMaxSnapshots]{};
sync::SpinLock snapshot_lock{};
uint64_t next_id = 1;

const Image* find_image(const char* path) {
    if (!path) return nullptr;
    for (const auto& image : images)
        if (str::equals(image.path, path)) return &image;
    return nullptr;
}
bool valid_token(uint64_t t) {
    return (t & ~kIdMask) == kTag && (t & kIdMask);
}
Snapshot* find_live_locked(const void* handle) {
    const uint64_t token = reinterpret_cast<uint64_t>(handle);
    if (!valid_token(token)) return nullptr;
    for (auto& s : snapshots)
        if (s.state == State::Live && s.token == token) return &s;
    return nullptr;
}
} // namespace

extern "C" const void* neko_nv_firmware_snapshot_acquire(NekoNvAdapterRef* lease, const void* owner,
                                                         const void* pci, const char* path,
                                                         const void** out, uint32_t* size) {
    if (!out || !size || !!owner != !!pci || !!owner != !!lease || !neko_nv_can_sleep()) return nullptr;
    const auto* image = find_image(path);
    if (!image) return nullptr;
    if (lease) {
        NekoNvAdapterView view{};
        void* checked = nullptr;
        if (!neko_nv_adapter_ref_view(lease, &view) || view.native != owner ||
            neko_nv_adapter_ref_pci(lease, &checked) != NEKO_NV_PCI_OK || checked != pci)
            return nullptr;
    }
    Snapshot* slot = nullptr;
    uint64_t token = 0;
    {
        sync::ScopedLock guard(snapshot_lock);
        if (!next_id || next_id > kIdMask) return nullptr;
        for (auto& s : snapshots) if (s.state == State::Empty) { slot = &s; break; }
        if (!slot) return nullptr;
        token = kTag | next_id++;
        *slot = {State::Loading, token, owner, pci, image, nullptr, {}};
    }
    // The original exact VFS size, signed digest and GSP-version check run
    // for EVERY newly opened snapshot. No registry lock held across I/O,
    // heap allocation, hashing or upstream parser. No input bytes changed.
    const void* data = read_image(*image);
    // A real caller's retained ticket prevents detach throughout slow I/O.
    // Recheck the actual live PCI identity before committing the snapshot;
    // no registry call occurs while holding snapshot_lock. If closure starts
    // after this last check, this is an already-admitted retained operation,
    // never a new ticket: terminal retirement must wait for its real release.
    if (data && lease) {
        void* current = nullptr;
        if (neko_nv_adapter_ref_pci(lease, &current) != NEKO_NV_PCI_OK || current != pci) {
            heap::free(const_cast<void*>(data));
            data = nullptr;
        }
    }
    term::write("[nvidia] ");
    term::write(image->path);
    term::write(data ? " verified\n" : " unavailable or invalid\n");
    {
        sync::ScopedLock guard(snapshot_lock);
        if (slot->state != State::Loading || slot->token != token)
            panic("NVIDIA firmware snapshot load owner changed");
        if (!data) {
            *slot = {};
            return nullptr;
        }
        slot->data = data;
        if (lease) {
            if (!lease->token || !lease->generation) neko_nv_adapter_lifetime_fault();
            slot->lease = *lease;
            *lease = {}; // transfer the same exact ownership; no extra hold
        }
        slot->state = State::Live;
    }
    // Only the exact newly issued opaque handle can retire this data. The
    // returned const bytes are valid until that held handle is released.
    *out = data;
    *size = image->size;
    return reinterpret_cast<const void*>(token);
}

extern "C" int neko_nv_firmware_snapshot_matches(const void* handle, const void* owner,
                                                   const void* pci, const char* path,
                                                   const void* data, uint32_t size) {
    if (!path || !data || !size || !!owner != !!pci) return 0;
    const auto* image = find_image(path);
    if (!image) return 0;
    sync::ScopedLock guard(snapshot_lock);
    const auto* slot = find_live_locked(handle);
    return slot && slot->owner == owner && slot->pci == pci && slot->image == image &&
           slot->data == data && image->size == size &&
           bool(slot->lease.token) == bool(owner) && bool(slot->lease.generation) == bool(owner);
}

extern "C" int neko_nv_firmware_snapshot_release(const void* handle, int preflight) {
    if ((preflight != 0 && preflight != 1) || !neko_nv_can_sleep()) return 0;
    Snapshot* slot = nullptr;
    const void* data = nullptr;
    NekoNvAdapterRef lease{};
    {
        sync::ScopedLock guard(snapshot_lock);
        slot = find_live_locked(handle);
        if (!slot || (slot->owner == nullptr) != bool(preflight) ||
            !!slot->owner != !!slot->pci || !slot->data ||
            bool(slot->lease.token) != !bool(preflight) ||
            bool(slot->lease.generation) != !bool(preflight))
            return 0;
        data = slot->data;
        lease = slot->lease;
        // Close admission before free. A replay, different role, or copy
        // of the const data pointer cannot free this or another snapshot.
        slot->state = State::Retiring;
    }
    heap::free(const_cast<void*>(data)); // exact stored owner; never caller-supplied address
    // Exact stored adapter lease, not caller-supplied state. Retiring stays
    // visible until both resources have gone. Never nest these two locks.
    if (!preflight && !neko_nv_adapter_ref_release(&lease)) neko_nv_adapter_lifetime_fault();
    {
        sync::ScopedLock guard(snapshot_lock);
        if (slot->state != State::Retiring ||
            slot->token != reinterpret_cast<uint64_t>(handle))
            panic("NVIDIA firmware snapshot retirement owner changed");
        *slot = {};
    }
    return 1;
}

extern "C" int neko_nv_firmware_snapshot_idle() {
    sync::ScopedLock guard(snapshot_lock);
    for (const auto& s : snapshots)
        if (s.state != State::Empty || s.token || s.owner || s.pci || s.image || s.data ||
            s.lease.token || s.lease.generation)
            return 0;
    return 1;
}
