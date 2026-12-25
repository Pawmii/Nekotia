// Authenticated kernel modules from the initial RAM disk.
#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#include <optional/monocypher-ed25519.h>
#include "public.hpp"

extern "C" const uint8_t __symbols_start[];

namespace neko::irq { bool selftest_msi_lifetime(); } // x86 integration tests only

namespace neko::drivers {
namespace {
using namespace proc;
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
};
Module modules[] = {
#define DRIVER(name) {#name, "/lib/drivers/" #name ".drv", "/dev/drivers/" #name, 0, nullptr, nullptr},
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
sync::SpinLock invocation_lock{};
LoadInvocation invocation{};
uint64_t next_invocation = 1;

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
    if (invocation.epoch || invocation.module || invocation.entry || invocation.thread)
        panic("drivers: unexpected nested NVIDIA load invocation");
    auto* thread = initializer_thread();
    if (!(irq.flags & (1u << 9)) || !thread || !entry) return kErrAccess;
    if (!next_invocation || next_invocation == ~uint64_t(0)) return kErrLimit;
    epoch = next_invocation++;
    invocation = {epoch, &module, entry, thread};
    return 0;
}

void end_invocation(Module& module, LoadEntry entry, uint64_t epoch) {
    cpu::InterruptGuard irq;
    sync::ScopedLock guard(invocation_lock);
    // Do not publish or unmap the module if the actual invocation owner is
    // unexpectedly lost. No new owner may overwrite a live receipt.
    if (!(irq.flags & (1u << 9)) || !epoch || invocation.epoch != epoch ||
        invocation.module != &module || invocation.entry != entry ||
        !invocation.thread || initializer_thread() != invocation.thread)
        panic("drivers: NVIDIA load invocation owner lost");
    invocation = {};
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

void release(uint64_t base, uint32_t size) {
    for (uint32_t offset = 0; offset < size; offset += kPage) {
        uint64_t page = base + offset;
        auto* frame = pmm::phys_to_virt(vmm::translate(page));
        if (!vmm::unmap(page)) panic("driver page missing");
        pmm::free_page(frame);
    }
}

// Called at boot before publication, or under lock. No second read from the
// filesystem after verification. Zero-filled frames supply .bss and padding.
int64_t load(size_t i) {
    auto& m = modules[i];
    if (m.size) return kErrExists;
    Image image;
    auto r = image.read(i);
    if (r < 0) return r;
    Header h{};
    r = image.verify(i, h);
    if (r < 0) return r;
    uint64_t base = kBases[i];
    using F = vmm::PageFlags;
    if (!vmm::map_fresh(base, h.size, F::Write)) return kErrNoMemory;
    mem::copy(reinterpret_cast<void*>(base), image.data + sizeof(h), image.length - sizeof(h) - kSignature);
    for (uint32_t offset = 0; offset < h.ro_end; offset += kPage) {
        if (!vmm::protect(base + offset, offset < h.rx_end ? F::Execute : F::None)) {
            release(base, h.size);
            return kErrIo;
        }
    }
    const auto entry = reinterpret_cast<LoadEntry>(base + h.load);
    if (str::equals(m.name, "nvidia")) {
        uint64_t epoch = 0;
        r = begin_invocation(m, entry, epoch);
        if (r == 0) {
            const auto wrong_entry = reinterpret_cast<LoadEntry>(base + h.unload);
            if (current_load_epoch(entry) != epoch || current_load_epoch(nullptr) ||
                (wrong_entry != entry && current_load_epoch(wrong_entry)))
                panic("drivers: NVIDIA load invocation query invariant failed");
            r = entry();
            // Every returning path, including a real negative load, retires
            // the same owner before the existing unmap or publication.
            end_invocation(m, entry, epoch);
            if (current_load_epoch(entry))
                panic("drivers: NVIDIA load invocation still live after return");
            if (sysinfo::integration_test_requested())
                term::write("[drivers] authenticated NVIDIA load invocation owner verified and retired; no full RM admission\n");
        }
    } else {
        r = entry();
    }
    if (r < 0) {
        release(base, h.size);
        return r;
    }
    m.unload = reinterpret_cast<decltype(m.unload)>(base + h.unload);
    m.ioctl = reinterpret_cast<decltype(m.ioctl)>(base + h.ioctl);
    m.size = h.size;
    return 0;
}

int64_t unload(size_t i) {
    auto& m = modules[i];
    if (!m.size) return kErrNotFound;
    auto r = m.unload();
    if (r < 0) return r;
    m.ioctl = nullptr;
    m.unload = nullptr;
    release(kBases[i], m.size);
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

void early_init() {
    // Required by the generated keyboard IRQ, RTC syscall and boot adapters.
    int64_t r = load(0);
    report(modules[0], r);
    if (r < 0) panic("required platform.drv missing, incompatible or untrusted");
}

void init() {
    vfs::mkdir("/dev/drivers");
    for (size_t i = 0; i < kCount; ++i) {
        auto& m = modules[i];
        if (i) report(m, load(i));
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
    for (size_t i = 0; i < kCount; ++i) {
        auto& m = modules[i];
        if (!m.ioctl || m.ioctl(0xd000, 0) != 1) return false;
        if (vmm::translate(kBases[i] + m.size - kPage) == ~uint64_t(0) ||
            vmm::translate(kBases[i] + m.size) != ~uint64_t(0)) return false;
        display::Info info{};
        if (str::equals(m.name, "bochs") && display::info(0, info) && str::equals(info.driver, "bochs")) {
            vfs::File* fb = nullptr;
            if (vfs::open("/dev/fb0", vfs::kRead, fb)) return false;
            auto busy = unload(i);
            vfs::close(fb);
            if (busy != kErrBusy || unload(i) || !display::info(0, info) || !str::equals(info.driver, "bootfb") ||
                load(i) || !display::info(0, info) || !str::equals(info.driver, "bochs")) return false;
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
        if (unload(0) != kErrBusy || unload(i) || vmm::translate(kBases[i]) != ~uint64_t(0) ||
            unload(i) != kErrNotFound || load(i) || load(i) != kErrExists || m.ioctl(0xd011, 0) ||
            m.ioctl(0xd010, 0) < 0 || m.ioctl(0xffff, 0) != kErrNotSupported) return false;
    }
    return true;
}
}  // namespace neko::drivers
