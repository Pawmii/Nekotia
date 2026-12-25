// Authenticated kernel modules from the initial RAM disk.
#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#if defined(NEKO_NV_LOAD_ROLLBACK_FIXTURE) && NEKO_NV_LOAD_ROLLBACK_FIXTURE
#include <neko/cc_platform.hpp>
#endif
#include <optional/monocypher-ed25519.h>
#include "public.hpp"
#include "module_image_internal.hpp"

extern "C" const uint8_t __symbols_start[];

namespace neko::irq { bool selftest_msi_lifetime(); } // x86 integration tests only

namespace neko::drivers {
namespace {
using namespace proc;
namespace image_storage = vmm::module_image;
constexpr uint32_t kPage = pmm::kPageSize, kSignature = 64;
// Generated from the preliminary links, bound to signed images by the kernel hash.
constexpr uint64_t kBases[] = {
#include "layout.inc"
};
constexpr uint32_t image_size(size_t i) { return kBases[i + 1] - kBases[i] - kPage; }

// scripts/build-driver.py writes this header followed by initialized bytes and
// the Ed25519 signature over both. All offsets are relative to the module base.
struct Header {
    char magic[8];
    uint32_t index, rx_end, ro_end, size, load, unload, ioctl;
    uint8_t kernel[32];
};
static_assert(sizeof(Header) == 68);

struct Module {
    const char* name;
    const char* path;
    const char* device;
    uint32_t size;
    int64_t (*unload)();
    int64_t (*ioctl)(uint64_t, uint64_t);
    image_storage::Lease image;
};
Module modules[] = {
#define DRIVER(name) {#name, "/lib/drivers/" #name ".drv", "/dev/drivers/" #name, 0, nullptr, nullptr, {}},
#include "catalog.inc"
#undef DRIVER
};
constexpr size_t kCount = sizeof(modules) / sizeof(*modules);
static_assert(sizeof(kBases) / sizeof(*kBases) == kCount + 1);
sync::Mutex lock{};

// Separate from the dispatcher mutex (which may be held across load). Only
// the actual authenticated NVIDIA load call creates this receipt. Kernel
// storage survives any unsuccessful module load and subsequent fresh image.
using LoadEntry = int64_t (*)();
struct LoadInvocation {
    uint64_t epoch;
    Module* module;
    LoadEntry entry;
    sched::Thread* thread;
};
struct PublishedInvocation {
    uint64_t epoch;
    Module* module;
    LoadEntry entry;
};
sync::SpinLock invocation_lock{};
LoadInvocation invocation{};
PublishedInvocation published_invocation{};
uint64_t next_invocation = 1;
uint64_t verified_publication_epoch;

bool invocation_empty_locked() {
    return !invocation.epoch && !invocation.module && !invocation.entry && !invocation.thread;
}

bool publication_empty_locked() {
    return !published_invocation.epoch && !published_invocation.module &&
        !published_invocation.entry && !verified_publication_epoch;
}

bool publication_empty() {
    sync::ScopedLock guard(invocation_lock);
    return publication_empty_locked();
}

// Interrupts disabled by the caller. An active synchronous call owns its
// live native Thread until return; the scheduler's numeric IDs can wrap.
sched::Thread* initializer_thread() {
    if (!sched::running()) return nullptr;
    auto* t = sched::current();
    if (!t || t == smp::this_cpu()->idle || t->process || exc::state()->irq_depth)
        return nullptr;
    return t;
}

int64_t begin_invocation(Module& module, LoadEntry entry, uint64_t& epoch) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(invocation_lock);
    if (!invocation_empty_locked() || !publication_empty_locked())
        panic("drivers: unexpected existing NVIDIA load or publication owner");
    auto* thread = initializer_thread();
    if (!(irq.flags & (1u << 9)) || !thread || !entry) return kErrAccess;
    if (!next_invocation || next_invocation == ~uint64_t(0)) return kErrLimit;
    epoch = next_invocation++;
    invocation = {epoch, &module, entry, thread};
    return 0;
}

LoadInvocation end_invocation(Module& module, LoadEntry entry, uint64_t epoch) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(invocation_lock);
    // Do not publish or unmap the module if the actual invocation owner is
    // unexpectedly lost. No new owner may overwrite a live receipt.
    if (!(irq.flags & (1u << 9)) || !epoch || invocation.epoch != epoch ||
        invocation.module != &module || invocation.entry != entry ||
        !invocation.thread || initializer_thread() != invocation.thread || !publication_empty_locked())
        panic("drivers: NVIDIA load invocation owner lost");
    const LoadInvocation completed = invocation;
    invocation = {};
    return completed; // never derive a new receipt from an untrusted scalar
}

void commit_invocation(const LoadInvocation& completed, Module& module, LoadEntry entry) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(invocation_lock);
    if (!(irq.flags & (1u << 9)) || !completed.epoch || completed.epoch == ~uint64_t(0) ||
        next_invocation != completed.epoch + 1 || completed.module != &module || completed.entry != entry ||
        !completed.thread || completed.thread != initializer_thread() || !module.size || !module.ioctl || !module.unload ||
        !module.image.generation ||
        !invocation_empty_locked() || !publication_empty_locked())
        panic("drivers: NVIDIA committed load owner not established");
    // Only after actual successful callback return AND dispatcher publication.
    // SpinLock release/acquire orders the initializer's candidate/stage and
    // VFS generation stores before any admitted named open. This is not a
    // revocable operation lease: this module's unload remains Busy.
    published_invocation = {completed.epoch, &module, entry};
}

#if defined(NEKO_NV_LOAD_ROLLBACK_FIXTURE) && NEKO_NV_LOAD_ROLLBACK_FIXTURE
bool verified_publication(const Module& module, uint64_t epoch) {
    sync::ScopedLock guard(invocation_lock);
    return epoch && published_invocation.epoch == epoch && published_invocation.module == &module &&
        published_invocation.entry && verified_publication_epoch == epoch;
}
#endif

bool publication_selftest_complete() {
    if (!sysinfo::integration_test_requested()) return true;
    sync::ScopedLock guard(invocation_lock);
    for (const auto& m : modules)
        if (str::equals(m.name, "nvidia"))
            return published_invocation.module == &m && published_invocation.entry &&
                published_invocation.epoch && verified_publication_epoch == published_invocation.epoch;
    return true;
}

constexpr const char* nvidia_control_path = "/dev/nvidiactl";

uint32_t check_uncommitted_control(LoadEntry entry, LoadEntry other) {
    // Actual successful module callback linked its final owned Device. The
    // active invocation has retired, but the kernel has not committed it.
    // Denial must not just be caused by trying to open from atomic context.
    {
        cpu::InterruptGuard irq;
        if (!(irq.flags & (1u << 9)) || !initializer_thread())
            panic("drivers: NVIDIA precommit test outside native initializer context");
    }
    if (!publication_empty() || published_load_epoch(entry) || published_load_epoch(nullptr) ||
        other == entry || published_load_epoch(other))
        panic("drivers: unexpected NVIDIA publication before commit");
    vfs::Stat before{}, after{};
    if (vfs::stat(nvidia_control_path, before) || before.type != vfs::Type::Device || !before.id)
        panic("drivers: successful NVIDIA load did not link its control Device");
    vfs::File* denied = nullptr;
    if (vfs::open(nvidia_control_path, vfs::kRead, denied) != kErrAccess || denied ||
        vfs::stat(nvidia_control_path, after) || after.type != vfs::Type::Device || after.id != before.id)
        panic("drivers: retired, uncommitted NVIDIA load admitted or changed its control Device");
    return before.id;
}

bool check_committed_control(const LoadInvocation& completed, LoadEntry other, uint32_t node_id) {
    if (!node_id || published_load_epoch(completed.entry) != completed.epoch ||
        published_load_epoch(nullptr) || other == completed.entry || published_load_epoch(other)) return false;
    vfs::File* held = nullptr;
    if (vfs::open(nvidia_control_path, vfs::kRead, held) || !held) return false;
    vfs::Stat st{};
    const bool exact = !vfs::fstat(held, st) && st.type == vfs::Type::Device && st.id == node_id &&
        !vfs::supports_poll_events(held) && !vfs::poll(held, vfs::kPollIn | vfs::kPollOut);
    vfs::close(held);
    if (!exact) return false;
    sync::ScopedLock guard(invocation_lock);
    if (published_invocation.epoch != completed.epoch || published_invocation.module != completed.module ||
        published_invocation.entry != completed.entry || verified_publication_epoch) return false;
    verified_publication_epoch = completed.epoch;
    return true;
}

struct Image {
    uint8_t* data = nullptr;
    size_t length = 0;
    ~Image() { if (data) heap::free(data); }

    int64_t read(size_t index) {
        vfs::File* f = nullptr;
        int64_t error = vfs::open(modules[index].path, vfs::kRead, f);
        if (error < 0) return error;
        vfs::Stat st{};
        error = vfs::fstat(f, st);
        if (error == 0 && (st.type != vfs::Type::File || st.size <= sizeof(Header) + kSignature ||
                           st.size > sizeof(Header) + image_size(index) + kSignature))
            error = kErrBadExecutable;
        if (error == 0) {
            data = static_cast<uint8_t*>(heap::alloc(st.size));
            if (!data) error = kErrNoMemory;
        }
        while (!error && length < st.size) {
            int64_t n = vfs::read(f, data + length, st.size - length);
            if (n <= 0) error = n ? n : kErrIo;
            else length += n;
        }
        vfs::close(f);
        return error;
    }

    int64_t verify(size_t index, Header& h) const {
        if (length <= sizeof(Header) + kSignature) return kErrBadExecutable;
        size_t signed_size = length - kSignature;
        if (crypto_ed25519_check(data + signed_size, kDriverKey, data, signed_size) != 0) return kErrAccess;
        mem::copy(&h, data, sizeof(h));
        const size_t bytes = signed_size - sizeof(h);
        if (mem::compare(h.magic, "NEKOSYS1", 8) || h.index != index ||
            mem::compare(h.kernel, __symbols_start, sizeof(h.kernel)) ||
            !h.rx_end || h.rx_end > h.ro_end || h.ro_end > h.size || h.size != image_size(index) ||
            ((h.rx_end | h.ro_end | h.size) % kPage) || bytes > h.size ||
            h.load >= h.rx_end || h.unload >= h.rx_end || h.ioctl >= h.rx_end ||
            h.load >= bytes || h.unload >= bytes || h.ioctl >= bytes) return kErrBadExecutable;
        return 0;
    }
};

// Called at boot before publication, or under lock. No second read from the
// filesystem after verification. Zero-filled frames supply .bss and padding.
int64_t load(size_t i) {
    auto& m = modules[i];
    if (m.size) {
        if (!m.ioctl || !m.unload || !image_storage::live(&m, m.image))
            panic("drivers: missing native live image owner");
        return kErrExists;
    }
    if (m.ioctl || m.unload || m.image.generation || m.image.slot || !image_storage::idle(&m, uint32_t(i)))
        panic("drivers: native image slot not retired");
    Image image;
    auto r = image.read(i);
    if (r < 0) return r;
    Header h{};
    r = image.verify(i, h);
    if (r < 0) return r;
    uint64_t base = kBases[i];
    image_storage::Lease owned{};
    switch (image_storage::acquire(&m, uint32_t(i), owned)) {
        case image_storage::Result::Ok: break;
        case image_storage::Result::NoMemory: return kErrNoMemory;
        case image_storage::Result::Limit: return kErrLimit;
        case image_storage::Result::Unavailable: return kErrIo;
    }
    mem::copy(reinterpret_cast<void*>(base), image.data + sizeof(h), image.length - sizeof(h) - kSignature);
    // Actual private exact RX/R/RW alias transition and checked local +
    // remote invalidation before executing the authenticated entry.
    image_storage::seal(&m, owned, h.rx_end, h.ro_end);
    const auto entry = reinterpret_cast<LoadEntry>(base + h.load);
    const auto wrong_entry = reinterpret_cast<LoadEntry>(base + h.unload);
    const bool nvidia = str::equals(m.name, "nvidia");
    LoadInvocation completed{};
    uint32_t precommit_node = 0;
    if (nvidia) {
        uint64_t epoch = 0;
        r = begin_invocation(m, entry, epoch);
        if (r == 0) {
            if (current_load_epoch(entry) != epoch || current_load_epoch(nullptr) ||
                (wrong_entry != entry && current_load_epoch(wrong_entry)))
                panic("drivers: NVIDIA load invocation query invariant failed");
            r = entry();
            // Every returning path, including a real negative load, retires
            // the same owner before the existing unmap or publication.
            completed = end_invocation(m, entry, epoch);
            if (current_load_epoch(entry))
                panic("drivers: NVIDIA load invocation still live after return");
            if (sysinfo::integration_test_requested())
                term::write("[drivers] authenticated NVIDIA load invocation owner verified and retired; no full RM admission\n");
        }
    } else {
        r = entry();
    }
    if (r < 0) {
        if (nvidia && !publication_empty()) panic("drivers: NVIDIA negative load has a committed owner");
        image_storage::retire(&m, owned);
        return r;
    }
    if (nvidia) {
        // A successful module callback cannot be turned into a negative
        // result after the final named node has been linked.
        if (r || !completed.epoch) panic("drivers: invalid successful NVIDIA load receipt");
        if (sysinfo::integration_test_requested()) precommit_node = check_uncommitted_control(entry, wrong_entry);
    }
    m.image = owned;
    owned = {};
    m.unload = reinterpret_cast<decltype(m.unload)>(base + h.unload);
    m.ioctl = reinterpret_cast<decltype(m.ioctl)>(base + h.ioctl);
    m.size = h.size;
    if (nvidia) {
        commit_invocation(completed, m, entry);
        if (sysinfo::integration_test_requested()) {
            const bool ok = check_committed_control(completed, wrong_entry, precommit_node);
            term::write(ok ? "\n[drivers] actual retired-precommit NVIDIA control open denied, committed same Device and File verified; no RM admission\n" :
                             "\n[drivers] NVIDIA committed control publication check FAILED\n");
            // A diagnostic failure is a failed selftest, not permission to
            // unmap the already committed module or withdraw its callbacks.
        }
    }
    return 0;
}

#if defined(NEKO_NV_LOAD_ROLLBACK_FIXTURE) && NEKO_NV_LOAD_ROLLBACK_FIXTURE
// Only the dedicated boot integration image exercises this actual failure.
// The protected directory is native VFS storage, not a module callback.
constexpr const char* rollback_control_path = "/dev/nvidiactl";
constexpr const char* rollback_caps_parent = "/proc/driver/nvidia";
constexpr const char* rollback_caps_path = "/proc/driver/nvidia/capabilities";
uint8_t rollback_owner;
bool load_rollback_verified;

uint64_t cold_next_invocation() {
    sync::ScopedLock guard(invocation_lock);
    if (invocation.epoch || invocation.module || invocation.entry || invocation.thread) return 0;
    return next_invocation;
}

bool path_absent(const char* path) {
    vfs::Stat st{};
    return vfs::stat(path, st) == kErrNotFound;
}

bool rollback_image_pages(size_t i, bool mapped, uint64_t* retired = nullptr) {
    auto& m = modules[i];
    // Exact native image and guard PTEs plus the actual backing receipt.
    // A retired generation is recorded only after checked TLB completion
    // and actual PMM return; not a global PMM counter/leak measurement.
    return mapped ? image_storage::live(&m, m.image) :
        !m.image.generation && !m.image.slot && image_storage::idle(&m, uint32_t(i), retired);
}

bool rollback_dir(uint32_t generation, vfs::Stat& st) {
    return generation && vfs::check_owned(rollback_control_path, &rollback_owner, generation) == 0 &&
        vfs::stat(rollback_control_path, st) == 0 && st.type == vfs::Type::Directory && st.id && !st.size;
}

int64_t rollback_fixture_failed(const char* why) {
    term::write("\n[drivers] NVIDIA negative-load fixture REFUSED/FAILED: ");
    term::write(why);
    term::write("\n");
    return kErrIo;
}

bool rollback_lab_profile() {
    // The isolated runner fixes TCG and does not accept passthrough or extra
    // devices. CPUID alone is NOT a proof of physical hardware absence.
    const auto cc = cc_platform::inspect();
    if (cc.hypervisor != cc_platform::Hypervisor::Tcg || !cc_platform::permits_nonconfidential_config(cc) ||
        !pci::count() || pci::find(0x10de, 0xffff) >= 0) return false;
    const int32_t endpoint = pci::find(0x1b36, 0x0005);
    if (endpoint < 0 || pci::find(0x1b36, 0x0005, uint32_t(endpoint) + 1) >= 0) return false;
    const auto* child = pci::get(uint32_t(endpoint));
    if (!child || child->header_type || child->class_code || child->subclass != 0xff) return false;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (!d || d->segment || d->bus || d->header_type || d->vendor_id == 0x10de) return false;
    }
    // Validate the actual boot-recursed flat fixture and every enumerated
    // function's current identity via the existing mediated route API.
    // Unscanned advertised ECAM buses remain unknown; never change the
    // global PCI inventory-complete fact or infer general hardware absence.
    pci::UpstreamRoute route{};
    if (pci::resolve_upstream(uint32_t(endpoint), route) != pci::RouteResult::Ok || route.bridge_count ||
        route.root_port != pci::kNoRouteDevice || route.other_root_port != pci::kNoRouteDevice ||
        route.root_pcie_cap || route.first_pcie_cap) return false;
    const auto* host = pci::get(route.host);
    return host && !host->header_type && host->class_code == 6 && !host->subclass;
}

int64_t load_rollback_fixture(size_t i) {
    bool initializer = false;
    {
        cpu::InterruptGuard irq;
        initializer = sysinfo::integration_test_requested() && (irq.flags & (1u << 9)) && initializer_thread();
    }
    if (!initializer) return rollback_fixture_failed("not the native integration initializer");
    if (!rollback_lab_profile()) return rollback_fixture_failed("not the isolated TCG flat PCI test profile");
    term::write("\n[drivers] isolated TCG flat PCI fixture and no enumerated NVIDIA function verified; no firmware-wide PCI absence claim\n");
    if (!pci::inventory_complete())
        term::write("[drivers] firmware-wide PCI inventory remains incomplete; using the closed emulated profile only\n");
    sync::MutexGuard guard(lock);
    auto& m = modules[i];
    const uint64_t before = cold_next_invocation();
    uint64_t before_image = 0;
    if (m.size || m.ioctl || m.unload || !publication_empty() || !before || before > ~uint64_t(0) - 2 ||
        !rollback_image_pages(i, false, &before_image) || !path_absent(rollback_control_path) ||
        !path_absent(rollback_caps_parent) || !path_absent(rollback_caps_path))
        return rollback_fixture_failed("module, invocation or namespace not cold");

    uint32_t generation = 0;
    vfs::Stat original{}, remaining{};
    if (vfs::mkdir_owned(rollback_control_path, &rollback_owner, generation) != 0)
        return rollback_fixture_failed("could not create the private conflict directory");
    if (!rollback_dir(generation, original))
        return rollback_fixture_failed("conflict directory ownership not established");

    // The normal authenticated loader and actual module run unmodified.
    // Its final owned per-open publication encounters our existing child
    // and returns EEXIST; all real module-owned resources must retire via
    // the module's existing negative return guards before image release.
    const int64_t rejected = load(i);
    const uint64_t after_rejection = cold_next_invocation();
    uint64_t retired_image = 0;
    const bool unpublished = !m.size && !m.ioctl && !m.unload && after_rejection &&
        publication_empty() && rollback_image_pages(i, false, &retired_image) && retired_image > before_image;
    const bool same_dir = rollback_dir(generation, remaining) && remaining.id == original.id;
    if (!unpublished || !same_dir)
        return rollback_fixture_failed("first load did not leave an unmapped image and exact conflict owner");
    // Only retire our actual directory, never anything published by the
    // module or another owner. Unexpected clean failure is not retried.
    if (vfs::remove_owned(rollback_control_path, &rollback_owner, generation) != 0 ||
        !path_absent(rollback_control_path) ||
        vfs::check_owned(rollback_control_path, &rollback_owner, generation) != kErrNotFound)
        return rollback_fixture_failed("could not retire the exact conflict directory");
    if (rejected != kErrExists || after_rejection != before + 1 ||
        !path_absent(rollback_caps_parent) || !path_absent(rollback_caps_path))
        return rollback_fixture_failed("expected real callback conflict and complete unpublished rollback");
    term::write("\n[drivers] actual NVIDIA control namespace conflict returned -10; load receipt retired and image unmapped\n");

    // Re-enter only after the exact conflict, owner and old mappings have
    // retired. Authentication runs again; no module instance is adopted.
    const int64_t loaded = load(i);
    if (loaded != 0) {
        rollback_fixture_failed("fresh authenticated load failed");
        return loaded < 0 ? loaded : kErrIo;
    }
    vfs::Stat fresh{};
    if (cold_next_invocation() != after_rejection + 1 || !verified_publication(m, after_rejection) ||
        m.size != image_size(i) || !m.ioctl || !m.unload || m.image.generation <= retired_image ||
        !rollback_image_pages(i, true) ||
        vfs::stat(rollback_control_path, fresh) != 0 || fresh.type != vfs::Type::Device || !fresh.id || fresh.id == original.id ||
        vfs::check_owned(rollback_control_path, &rollback_owner, generation) != kErrAccess ||
        m.ioctl(0xd000, 0) != 1 || m.ioctl(0xd001, 0) != 0 || m.ioctl(0xd040, 0) != 1)
        return rollback_fixture_failed("fresh image, native receipt or probe-only control state not verified");
    load_rollback_verified = true;
    term::write("\n[drivers] negative module image strict retirement and fresh native lease verified\n");
    term::write("\n[drivers] actual NVIDIA control namespace collision, failed load image unmapped and fresh authenticated re-entry verified; no full RM admission\n");
    return 0;
}
#endif

int64_t unload(size_t i) {
    auto& m = modules[i];
    if (!m.size) return kErrNotFound;
    if (!m.unload || !m.ioctl || !image_storage::live(&m, m.image))
        panic("drivers: native module image owner missing on unload");
    auto r = m.unload();
    if (r < 0) return r;
    // NVIDIA currently returns Busy. A future successful unload must
    // first close/drain admitted operations and retire the real receipt;
    // do not mistake a live committed owner for an unloadable mapping.
    if (str::equals(m.name, "nvidia") && !publication_empty())
        panic("drivers: NVIDIA published admission still live on unload");
    m.ioctl = nullptr;
    m.unload = nullptr;
    image_storage::retire(&m, m.image);
    m.size = 0;
    return 0;
}

// The VFS owns only this permanent dispatcher. Even an fd kept open across
// unload never points into retired code. IOCTL arguments are scalars.
int64_t control(void* context, uint32_t, uint64_t request, uint64_t arg) {
    sync::MutexGuard guard(lock);
    auto& m = *static_cast<Module*>(context);
    return m.ioctl ? m.ioctl(request, arg) : kErrNotFound;
}
const vfs::DeviceOps ops{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, control};

void report(const Module& m, int64_t r) {
    term::write("[drivers] ");
    term::write(m.path);
    if (r == 0) term::write(" verified and loaded\n");
    else {
        term::write(r == kErrAccess ? " signature rejected " : " load failed ");
        term::write_dec(r);
        term::write("\n");
    }
}
}  // namespace

uint64_t current_load_epoch(int64_t (*entry)()) {
    sync::ScopedLock guard(invocation_lock);
    auto* thread = initializer_thread();
    return entry && invocation.module && invocation.epoch && thread &&
           entry == invocation.entry && thread == invocation.thread ? invocation.epoch : 0;
}

uint64_t published_load_epoch(int64_t (*entry)()) {
    sync::ScopedLock guard(invocation_lock);
    if (!entry || !sched::running()) return 0;
    auto* t = sched::current();
    // Unlike the active initializer query, an ordinary admitted open can
    // run on a user thread. An IRQ's interrupted identity is not a caller.
    if (!t || t == smp::this_cpu()->idle || exc::state()->irq_depth) return 0;
    return invocation_empty_locked() && published_invocation.module && published_invocation.epoch &&
        entry == published_invocation.entry ? published_invocation.epoch : 0;
}

void early_init() {
    // Actual pre-AP platform phase: reserve the exact linked catalogue
    // and its guards while the native BSP is the only admitted CPU.
    const void* owners[kCount];
    for (size_t i = 0; i < kCount; ++i) owners[i] = &modules[i];
    image_storage::register_catalogue(kBases, owners, uint32_t(kCount));
    // Required by the generated keyboard IRQ, RTC syscall and boot adapters.
    int64_t r = load(0);
    report(modules[0], r);
    if (r < 0) panic("required platform.drv missing, incompatible or untrusted");
    image_storage::finish_early();
}

void init() {
    // Boot's sole AP-start phase has completed. No later call can
    // re-enter the early BSP-only image lifetime.
    image_storage::enter_runtime();
    vfs::mkdir("/dev/drivers");
    for (size_t i = 0; i < kCount; ++i) {
        auto& m = modules[i];
        if (i) {
#if defined(NEKO_NV_LOAD_ROLLBACK_FIXTURE) && NEKO_NV_LOAD_ROLLBACK_FIXTURE
            if (str::equals(m.name, "nvidia")) report(m, load_rollback_fixture(i));
            else
#endif
            report(m, load(i));
        }
        if (vfs::create_device(m.device, &ops, &m) < 0) panic("driver control device unavailable");
    }
}

void list() {
    sync::MutexGuard guard(lock);
    for (const auto& m : modules) {
        term::write(m.path);
        term::write(m.size ? "  loaded  " : "  offline  ");
        term::write_size(m.size);
        term::write("  ");
        term::write(m.device);
        term::write("\n");
    }
}

int64_t dispatch(const uint8_t* action, const uint8_t* name, uint64_t request, uint64_t arg) {
    sync::MutexGuard guard(lock);
    for (size_t i = 0; i < kCount; ++i) {
        auto& m = modules[i];
        constexpr size_t prefix = sizeof("/lib/drivers/") - 1;
        if (!str::equals(name, m.name) && !str::equals(name, m.path + prefix) && !str::equals(name, m.path)) continue;
        if (str::equals(action, "load")) return load(i);
        if (str::equals(action, "unload")) return unload(i);
        if (str::equals(action, "ioctl")) return m.ioctl ? m.ioctl(request, arg) : kErrNotFound;
        return kErrBadArgument;
    }
    return kErrNotFound;
}

bool selftest() {
    // Only called by the guest integration suite; never arm a PCI source or expose a user-facing trigger.
    bool msi_ok = irq::selftest_msi_lifetime();
    term::write(msi_ok ? "[irq] MSI self-IPI, owner checks and late IRQ quarantine passed\n"
                       : "[irq] MSI callback lifetime FAILED\n");
    if (!msi_ok) return false;
    sync::MutexGuard guard(lock);
    bool warm_image_verified = false;
    for (size_t i = 0; i < kCount; ++i) {
        auto& m = modules[i];
        if (!image_storage::live(&m, m.image) || !m.ioctl || m.ioctl(0xd000, 0) != 1) return false;
        display::Info info{};
        if (str::equals(m.name, "bochs") && display::info(0, info) && str::equals(info.driver, "bochs")) {
            vfs::File* fb = nullptr;
            if (vfs::open("/dev/fb0", vfs::kRead, fb)) return false;
            const uint64_t old_image = m.image.generation;
            auto busy = unload(i);
            vfs::close(fb);
            uint64_t retired = 0;
            if (busy != kErrBusy || m.image.generation != old_image || !image_storage::live(&m, m.image) ||
                unload(i) || !image_storage::idle(&m, uint32_t(i), &retired) || retired != old_image ||
                !display::info(0, info) || !str::equals(info.driver, "bootfb") ||
                load(i) || m.image.generation <= retired || !image_storage::live(&m, m.image) ||
                !display::info(0, info) || !str::equals(info.driver, "bochs")) return false;
        }
        if (!str::equals(m.name, "stopwatch")) continue;
        Image img;
        Header h{};
        if (img.read(i) || img.verify(i, h) || img.verify(0, h) != kErrBadExecutable) return false;
        img.data[sizeof(h)] ^= 1;
        if (img.verify(i, h) != kErrAccess) return false;
        img.data[sizeof(h)] ^= 1;
        img.data[img.length - 1] ^= 1;
        if (img.verify(i, h) != kErrAccess) return false;
        const uint64_t old_image = m.image.generation;
        uint64_t retired = 0;
        if (unload(0) != kErrBusy || unload(i) || m.image.generation || m.image.slot ||
            !image_storage::idle(&m, uint32_t(i), &retired) || retired != old_image ||
            unload(i) != kErrNotFound || load(i) || m.image.generation <= retired ||
            !image_storage::live(&m, m.image) || load(i) != kErrExists || m.ioctl(0xd011, 0) ||
            m.ioctl(0xd010, 0) < 0 || m.ioctl(0xffff, 0) != kErrNotSupported) return false;
        warm_image_verified = true; // actual stopwatch cycle, never an absent catalogue item
    }
    if (!warm_image_verified || !publication_selftest_complete()) return false;
    term::write("\n[drivers] native module image strict retirement and fresh lease verified\n");
#if defined(NEKO_NV_LOAD_ROLLBACK_FIXTURE) && NEKO_NV_LOAD_ROLLBACK_FIXTURE
    // The dedicated profile must also prove the actual negative and fresh
    // load, even if the ordinary driver checks all succeeded.
    return load_rollback_verified;
#else
    return true;
#endif
}
}  // namespace neko::drivers
