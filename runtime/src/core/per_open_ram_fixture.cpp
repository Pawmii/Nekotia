// Private integration fixture for the actual VFS bounded per-open RAM view.
// No named device, vendor RM/client, arbitrary mapping backend or driver
// memory. Both underlying Files are ordinary anonymous native memfds.
#include <neko/firmware_boot.hpp>
#include <neko/per_open_ram_fixture.hpp>
#include <neko/runtime.hpp>
#include <neko/vfs.hpp>
#include "linux_internal.hpp"
#include "process_internal.hpp"

namespace neko::proc {
namespace {
constexpr uint64_t kPage = pmm::kPageSize;
constexpr uint64_t kBackingExtent = 3 * kPage;

struct FixtureView {
    vfs::File* backing; // actual own memfd; VFS separately retains it for the view
    uint32_t rights;
};

bool allowed() {
    return sysinfo::integration_test_requested() && fd_current() && !sched::killed();
}

void close_view(void* context, uint32_t) {
    auto* view = static_cast<FixtureView*>(context);
    if (!view) panic("per-open RAM fixture: missing context");
    vfs::close(view->backing);
    heap::free(view);
}

int64_t open_view(void* node_context, uint32_t flags, void*& context) {
    context = nullptr;
    if (node_context || !allowed() ||
        (flags != vfs::kRead && flags != (vfs::kRead | vfs::kWrite))) return kErrAccess;
    auto* view = static_cast<FixtureView*>(heap::alloc_zeroed(sizeof(FixtureView)));
    if (!view) return kErrNoMemory;
    view->rights = flags;
    int64_t result = linux::events::memfd_create_object(view->backing);
    if (!result) {
        // Use the genuine ordinary memfd write path to establish all three
        // real pages, not a dummy size or a supplied physical address.
        const uint8_t zero = 0;
        for (uint64_t i = 1; i <= 3 && !result; ++i) {
            const uint64_t last = i * kPage - 1;
            const int64_t at = vfs::seek(view->backing, int64_t(last), vfs::kSeekSet);
            if (at != int64_t(last)) result = at < 0 ? at : kErrIo;
            else {
                const int64_t wrote = vfs::write(view->backing, &zero, 1);
                if (wrote != 1) result = wrote < 0 ? wrote : kErrIo;
            }
        }
        if (!result && vfs::seek(view->backing, 0, vfs::kSeekSet) != 0) result = kErrIo;
    }
    uint64_t size = 0;
    if (!result && (!linux::events::memfd_size_of(view->backing, size) ||
                    size != kBackingExtent)) result = kErrIo;
    if (result) {
        close_view(view, flags);
        return result;
    }
    context = view;
    return 0;
}

const vfs::PerOpenDeviceOps kViewOps{open_view, close_view, nullptr};

int64_t resolve_view(void* context, uint32_t flags, vfs::SharedRamView& out) {
    out = {};
    auto* view = static_cast<FixtureView*>(context);
    if (!view || !view->backing || view->rights != flags) return kErrBadArgument;
    // Exact context-owned borrowed ordinary File, never a user-fed handle.
    out = {view->backing, kPage, kPage, flags};
    return 0;
}

int64_t make_pair(uint32_t rights, vfs::File*& frontend, vfs::File*& backing) {
    frontend = backing = nullptr;
    int64_t result = vfs::open_per_open_shared_object(&kViewOps, resolve_view, nullptr,
                                                    rights, frontend);
    if (result < 0) return result;
    auto* view = static_cast<FixtureView*>(vfs::per_open_context(frontend, &kViewOps));
    // Only this exact private fixture may return a second ordinary FD for
    // its own newly allocated memfd. The reusable VFS API has no getter.
    if (!view || view->rights != rights) result = kErrIo;
    else if (!(backing = vfs::try_dup(view->backing))) result = kErrLimit;
    if (result) { vfs::close(frontend); frontend = nullptr; }
    return result;
}
} // namespace

int64_t per_open_ram_fixture(uint64_t argument) {
    if (argument) return kErrBadArgument;
    if (!allowed()) return kErrNotSupported;
    vfs::File* files[4]{};
    int64_t result = make_pair(vfs::kRead | vfs::kWrite, files[0], files[1]);
    if (!result) result = make_pair(vfs::kRead, files[2], files[3]);
    if (result || files[0] == files[2] || files[1] == files[3]) {
        for (auto* file : files) vfs::close(file);
        return result ? result : kErrIo;
    }
    static_assert(kMaxFiles <= 256);
    FdReservation reservation;
    // Actual reserve consumes ALL input refs on every outcome. There is
    // no copyout or raw kernel token; simply return four ordinary FD numbers
    // only after their exact all-or-none publication transaction succeeds.
    result = reservation.reserve(files, 4);
    if (result != 4) return result < 0 ? result : kErrIo;
    uint64_t packed = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const int32_t fd = reservation.fd(i);
        if (fd < 0 || uint32_t(fd) >= kMaxFiles) return kErrIo;
        packed |= uint64_t(fd) << (8 * i);
    }
    result = reservation.commit();
    return result < 0 ? result : int64_t(packed);
}

} // namespace neko::proc
