// Dedicated native MMIO ownership service: immutable firmware/PCI provenance,
// a separate typed fixture owner, page-granular UC mapping leases and borrowed
// kernel views. The lower VMM boundary owns actual PTEs and alias exclusion.
// This code is absent from normal production builds.
#include "device_mmio_internal.hpp"

#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
#include <limine.h>
#include <neko/runtime.hpp>
#include <neko/cc_platform.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/pci.hpp>
#include <neko/process.hpp>
#include <neko/sched.hpp>

namespace neko::device_mmio {
namespace {
constexpr uint32_t kMaxBootRanges = 4096;
struct BootRange {
    uint64_t base, bytes;
    bool reserved;
};
BootRange boot_ranges[kMaxBootRanges]{};
uint32_t boot_count;
bool boot_captured, boot_valid, profile_enabled;

constexpr uint64_t kPhysicalLimit = 1ull << 52;
constexpr uint64_t kPage = pmm::kPageSize;

bool physical_unclaimed(uint64_t base, uint64_t bytes) {
    if (!boot_valid || base < (1ull << 20) || !bytes ||
        (base & (kPage - 1)) || (bytes & (kPage - 1)) ||
        base >= kPhysicalLimit || bytes > kPhysicalLimit - base) return false;
    for (uint32_t i = 0; i < boot_count; ++i) {
        const auto& range = boot_ranges[i];
        // Only a firmware reserved range or an undescribed hole can be
        // considered with the independent live PCI resource evidence.
        // Never allow RAM, reclaimable/ACPI/kernel/framebuffer/unknown
        // ranges, even where another entry calls the same bytes reserved.
        if (range.bytes && !range.reserved && base < range.base + range.bytes &&
            range.base < base + bytes) return false;
    }
    return true;
}

using Access = vmm::owned_mmio::Access;
using MapResult = vmm::owned_mmio::Result;
enum class Cache : uint8_t { Uncached };
enum class ClaimResult : uint8_t { Reserved, FirmwareActiveDma, DecodeDisabled, Denied };
struct OwnerLease { uint64_t generation; };
struct OwnerRecord {
    uint64_t generation, reservation;
    pci::FixtureBarFact bar;
    uint32_t mappings; // a live mapping or pending/quarantined teardown
    bool quarantined;
};
OwnerRecord owner{};
uint64_t next_generation = 1;
struct MapLease { uint64_t owner, generation; };
struct ViewLease { uint64_t owner, mapping, generation; };
struct BorrowedView {
    const volatile uint8_t* read;
    volatile uint8_t* write; // null for a read-only mapping
};
struct Mapping {
    uint64_t generation, owner, offset, length; // exact original byte extent
    uint64_t rounded_offset, rounded_length, virtual_base;
    Access access;
    uint64_t view_generation;
};
Mapping mapped{};
uint64_t next_mapping = 1, next_view = 1;
uint8_t reservation_identity; // never supplied by a caller; private to kernel
sync::Mutex owner_lock;

// Unlike Preattach, this owner object represents a separate explicit
// register-access authorization. Only the isolated TCG fixture issuer
// exists. The underlying reservation is a cooperative exclusion, never
// itself a grant of writable MMIO, PCI mutation, IRQ/DMA or GPU ownership.
bool matches(const OwnerLease& lease) {
    return lease.generation && owner.generation == lease.generation &&
           owner.reservation && !owner.quarantined;
}

bool same_bar(const pci::FixtureBarFact& a, const pci::FixtureBarFact& b) {
    return a.index == b.index && a.command == b.command && a.base == b.base && a.bytes == b.bytes;
}

bool current_locked(const OwnerLease& lease) {
    if (!matches(lease) || !profile_enabled ||
        !pci::reservation_current(owner.bar.index, &reservation_identity,
                                  pci::ReservationPurpose::Preattach, owner.reservation))
        return false;
    pci::FixtureBarFact live{};
    return pci::fixture_bar_fact(owner.bar.index, live) && same_bar(live, owner.bar) &&
           (live.command & 2u) && !(live.command & 4u) &&
           physical_unclaimed(live.base, live.bytes);
}

bool abandon(const pci::FixtureBarFact& fact, uint64_t reservation) {
    // No mapping exists at this stage. If software exclusion cannot be
    // relinquished correctly, retain a quarantined record rather than
    // forgetting the still-live reservation.
    if (!pci::release_reservation(fact.index, &reservation_identity,
                                  pci::ReservationPurpose::Preattach, reservation)) {
        owner = {0, reservation, fact, 0, true};
        return false;
    }
    return true;
}

ClaimResult claim_denied(const char* cause) {
    term::write("[owned-mmio] claim denied: "); term::write(cause); term::write("\n");
    return ClaimResult::Denied;
}

// Only the boot fixture can issue this owner; no real GPU issuer exists.
ClaimResult claim_fixture(OwnerLease& lease, uint32_t& observed_command) {
    sync::MutexGuard guard(owner_lock);
    if (owner.generation || owner.reservation || owner.quarantined || lease.generation ||
        !profile_enabled || proc::current() || proc::count()) return claim_denied("owner/profile/process state");
    if (!pci::fixture_verify_pci_inventory()) return claim_denied("bounded PCI inventory");

    uint32_t fixture = pci::kMaxDevices;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d && d->vendor_id == 0x1b36 && d->device_id == 0x0005) {
            if (fixture != pci::kMaxDevices) return claim_denied("duplicate emulated test device");
            fixture = i;
        }
    }
    pci::FixtureBarFact fact{};
    if (fixture >= pci::count() || !pci::fixture_bar_fact(fixture, fact)) {
        if (const auto* d = pci::get(fixture)) {
            term::write("[owned-mmio] emulated identity class/subclass/prog/revision/pin/BAR0 flags/bytes: ");
            term::write_udec(d->class_code); term::write("/");
            term::write_udec(d->subclass); term::write("/");
            term::write_udec(d->prog_if); term::write("/");
            term::write_udec(d->revision); term::write("/");
            term::write_udec(d->irq_pin); term::write("/");
            term::write_udec(d->bar_flags[0]); term::write("/");
            term::write_udec(d->bar_size[0]); term::write("\n");
        }
        return claim_denied("live emulated BAR identity/resource");
    }
    if (!physical_unclaimed(fact.base, fact.bytes)) return claim_denied("boot memory range");
    term::write("[owned-mmio] live PCI command "); term::write_udec(fact.command); term::write("\n");

    uint64_t token = 0;
    auto reserved = pci::reserve(fixture, &reservation_identity, pci::ReservationPurpose::Preattach, token);
    pci::FixtureBarFact after{};
    if (reserved != pci::ReservationResult::Reserved) {
        // Actual firmware-active DMA is a separate measured refusal, not
        // a positive ownership or writable mapping test. No config change.
        if (reserved == pci::ReservationResult::ActiveDma && !token && (fact.command & 4u) &&
            pci::reservation_purpose(fixture) == pci::ReservationPurpose::None &&
            pci::fixture_bar_fact(fixture, after) && same_bar(fact, after)) {
            observed_command = fact.command;
            return ClaimResult::FirmwareActiveDma;
        }
        term::write("[owned-mmio] reservation denial "); term::write_udec(uint32_t(reserved)); term::write("\n");
        return claim_denied("cooperative PCI exclusion");
    }
    if (!token || !pci::fixture_bar_fact(fixture, after) || !same_bar(fact, after) ||
        (fact.command & 4u) || !pci::reservation_current(fixture, &reservation_identity,
                                                        pci::ReservationPurpose::Preattach, token)) {
        if (token) abandon(fact, token);
        return claim_denied("changed BAR/command/reservation");
    }
    if (!(fact.command & 2u)) { // firmware didn't enable memory decoding
        if (!abandon(fact, token)) return ClaimResult::Denied;
        observed_command = fact.command;
        return ClaimResult::DecodeDisabled; // never set MEM, even in this fixture
    }
    if (!next_generation || next_generation == ~uint64_t(0)) {
        abandon(fact, token);
        return ClaimResult::Denied;
    }

    const uint64_t generation = next_generation++;
    auto acquired = vmm::owned_mmio::acquire(generation, fact.base, fact.bytes);
    if (acquired != MapResult::Ok) {
        if (acquired == MapResult::Quarantined) owner = {generation, token, fact, 0, true};
        else abandon(fact, token);
        return claim_denied("VMM alias/CPU/UC admission");
    }
    owner = {generation, token, fact, 0, false};
    lease = {generation};
    observed_command = fact.command;
    return ClaimResult::Reserved;
}

bool release_fixture(OwnerLease lease) {
    sync::MutexGuard guard(owner_lock);
    if (!matches(lease) || owner.mappings) return false;
    // No premature release when hardware/display/config identity changed,
    // or any lower VMM mapping/retired translation remains live.
    if (!current_locked(lease) || !vmm::owned_mmio::release(lease.generation) ||
        !pci::release_reservation(owner.bar.index, &reservation_identity,
                                  pci::ReservationPurpose::Preattach, owner.reservation)) {
        owner.quarantined = true;
        return false;
    }
    owner = {};
    return true;
}

bool mapping_matches(OwnerLease lease, MapLease map) {
    return matches(lease) && map.owner == lease.generation && map.generation &&
           owner.mappings == 1 && mapped.owner == map.owner && mapped.generation == map.generation;
}

bool map_fixture(OwnerLease lease, uint64_t offset, uint64_t bytes, Access access,
                 Cache cache, MapLease& out) {
    sync::MutexGuard guard(owner_lock);
    if (out.owner || out.generation || !current_locked(lease) || owner.mappings ||
        mapped.generation || !bytes || offset >= owner.bar.bytes || bytes > owner.bar.bytes - offset ||
        (access != Access::ReadOnly && access != Access::ReadWrite) || cache != Cache::Uncached ||
        !next_mapping || next_mapping == ~uint64_t(0)) return false;
    const uint64_t first = offset & ~(kPage - 1);
    const uint64_t end = offset + bytes;
    const uint64_t last = (end + kPage - 1) & ~(kPage - 1);
    if (last > owner.bar.bytes || last <= first) return false;
    uint64_t va = 0;
    auto result = vmm::owned_mmio::map(lease.generation, first, last - first, access, va);
    if (result != MapResult::Ok) {
        if (result == MapResult::Quarantined) {
            owner.mappings = 1;
            owner.quarantined = true;
        }
        return false;
    }
    if (!va || !vmm::owned_mmio::valid(lease.generation, first, last - first, access, va)) {
        // A successful lower mapping whose identity cannot be proved must
        // not become usable or release its owner. Never guess how to unmap.
        owner.mappings = 1;
        owner.quarantined = true;
        return false;
    }
    mapped = {next_mapping++, lease.generation, offset, bytes, first, last - first, va, access, 0};
    owner.mappings = 1;
    out = {lease.generation, mapped.generation};
    return true;
}

bool borrow_view(OwnerLease lease, MapLease map, Access access, ViewLease& out, BorrowedView& bytes) {
    sync::MutexGuard guard(owner_lock);
    if (out.owner || out.mapping || out.generation || bytes.read || bytes.write || !mapping_matches(lease, map) ||
        !current_locked(lease) || mapped.view_generation || access != mapped.access ||
        !next_view || next_view == ~uint64_t(0) ||
        !vmm::owned_mmio::valid(lease.generation, mapped.rounded_offset, mapped.rounded_length,
                                mapped.access, mapped.virtual_base)) return false;
    mapped.view_generation = next_view++;
    out = {lease.generation, map.generation, mapped.view_generation};
    auto* view = reinterpret_cast<volatile uint8_t*>(mapped.virtual_base + mapped.offset - mapped.rounded_offset);
    bytes = {view, access == Access::ReadWrite ? view : nullptr};
    return true;
}

bool return_view(OwnerLease lease, MapLease map, ViewLease view) {
    sync::MutexGuard guard(owner_lock);
    if (!mapping_matches(lease, map) || view.owner != lease.generation ||
        view.mapping != map.generation || !view.generation || view.generation != mapped.view_generation)
        return false;
    mapped.view_generation = 0;
    return true;
}

bool unmap_fixture(OwnerLease lease, MapLease map, uint64_t exact_length) {
    sync::MutexGuard guard(owner_lock);
    if (!mapping_matches(lease, map) || mapped.view_generation || exact_length != mapped.length)
        return false;
    // Even if live hardware provenance was lost, the known native PTE lease
    // can be safely withdrawn. Do not return any view after that loss.
    auto result = vmm::owned_mmio::unmap(lease.generation, mapped.rounded_offset,
                                         mapped.rounded_length, mapped.access, mapped.virtual_base);
    if (result != MapResult::Ok) {
        owner.quarantined = true;
        return false;
    }
    mapped = {};
    owner.mappings = 0;
    return true;
}

// The sole register consumer. QEMU's official pci-testdev documentation and
// implementation define test 0 (no eventfd), byte selector and byte counter
// accesses. Never perform this operation against another PCI identity or in
// a normal image. The fixed selector/data are not supplied by userspace.
// https://www.qemu.org/docs/master/specs/pci-testdev.html
// https://gitlab.com/qemu-project/qemu/-/blob/master/hw/misc/pci-testdev.c
uint32_t fixture_read32(const volatile uint8_t* regs, uint32_t off) {
    // pci-testdev implements byte accesses; assemble the little-endian header
    // instead of assuming the emulated register implements wide reads.
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; ++i) value |= uint32_t(regs[off + i]) << (8 * i);
    return value;
}

bool fixture_count(volatile uint8_t* regs) {
    regs[0] = 0; // select test 0, no eventfd
    if (regs[1] != 1 || fixture_read32(regs, 4) != 0x800 ||
        fixture_read32(regs, 8) != 0xfa || fixture_read32(regs, 12) != 0) return false;
    constexpr char name[] = "mmio-no-eventfd";
    for (uint32_t i = 0; i < sizeof(name); ++i)
        if (regs[16 + i] != uint8_t(name[i])) return false;
    regs[0x800] = 0xfa; // exactly one documented benign test write
    return fixture_read32(regs, 12) == 1;
}

[[noreturn]] void fixture_fail(const char* step) {
    term::write("[owned-mmio] FAIL: "); term::write(step); term::write("\n");
    power::test_exit(1);
}
} // namespace

void capture_boot_inventory(const limine_memmap_response* map) {
    // Called once on Limine's boot stack before any reclaim or allocator
    // dependency. Never consult the original response later.
    if (boot_captured) return;
    boot_captured = true;
    if (!map || !map->entries || !map->entry_count || map->entry_count > kMaxBootRanges)
        return;
    for (uint64_t i = 0; i < map->entry_count; ++i) {
        const auto* e = map->entries[i];
        if (!e || e->length > ~uint64_t(0) - e->base) return;
        boot_ranges[boot_count++] = {e->base, e->length, e->type == LIMINE_MEMMAP_RESERVED};
    }
    boot_valid = true;
}

void enable_fixture_profile() {
    // The private boot entry has already matched both exact boot tokens.
    // The dedicated QEMU runner forces TCG and no host passthrough.
    if (!sysinfo::integration_test_requested() || !boot_valid) return;
    auto report = cc_platform::inspect();
    profile_enabled = report.hypervisor == cc_platform::Hypervisor::Tcg &&
                      cc_platform::permits_nonconfidential_config(report);
}
bool fixture_profile_authorized() { return profile_enabled; }

void run_fixture_profile() {
    if (!profile_enabled) fixture_fail("profile/TCG/boot provenance");
    OwnerLease lease{};
    uint32_t command = 0;
    auto claim = claim_fixture(lease, command);
    if (claim == ClaimResult::FirmwareActiveDma) {
        MapLease rejected{};
        if (lease.generation || !(command & 4u) ||
            map_fixture(lease, 0, kPage, Access::ReadWrite, Cache::Uncached, rejected) ||
            rejected.owner || rejected.generation)
            fixture_fail("active DMA negative");
        term::write("[owned-mmio] firmware BME active; writable map denied\n");
        return;
    }
    if (claim == ClaimResult::DecodeDisabled) fixture_fail("firmware memory decoding disabled");
    if (claim != ClaimResult::Reserved || !lease.generation || !(command & 2u) || (command & 4u))
        fixture_fail("owner/provenance/alias admission");

    // All ordinary native mapping paths must refuse the active physical
    // aperture and protected VA arena, before the fixture touches a register.
    if (vmm::translate(vmm::kOwnedMmioEnd) != ~0ull ||
        vmm::translate(vmm::kIoProbeBase) != ~0ull ||
        vmm::map(vmm::kOwnedMmioEnd, owner.bar.base, vmm::PageFlags::Uncached) ||
        vmm::map_mmio(owner.bar.base, kPage) ||
        vmm::map_io_probe_ro(vmm::kIoProbeBase, owner.bar.base, kPage) ||
        vmm::map(vmm::kOwnedMmioBase, owner.bar.base, vmm::PageFlags::Uncached))
        fixture_fail("generic alias/arena exclusion");

    MapLease map{}, rejected{};
    const OwnerLease wrong{~uint64_t(0)};
    if (map_fixture(wrong, 0, kPage, Access::ReadWrite, Cache::Uncached, rejected) ||
        map_fixture(lease, 0, 0, Access::ReadWrite, Cache::Uncached, rejected) ||
        map_fixture(lease, kPage - 1, 2, Access::ReadWrite, Cache::Uncached, rejected) ||
        map_fixture(lease, 0, kPage, Access::ReadWrite, static_cast<Cache>(255), rejected) ||
        map_fixture(lease, 0, kPage, static_cast<Access>(255), Cache::Uncached, rejected) ||
        rejected.owner || rejected.generation)
        fixture_fail("mapping negative");
    if (!map_fixture(lease, 0, kPage, Access::ReadWrite, Cache::Uncached, map) ||
        map_fixture(lease, 0, kPage, Access::ReadOnly, Cache::Uncached, rejected) ||
        release_fixture(lease)) fixture_fail("mapping/owner lifetime");

    ViewLease view{}, rejected_view{};
    BorrowedView regs{};
    if (borrow_view(lease, map, Access::ReadOnly, rejected_view, regs) || regs.read || regs.write ||
        !borrow_view(lease, map, Access::ReadWrite, view, regs) || !regs.read || !regs.write ||
        unmap_fixture(lease, map, kPage) ||
        return_view(wrong, map, view))
        fixture_fail("view authorization/lifetime");
    const uint64_t first_va = reinterpret_cast<uint64_t>(regs.write);
    if (vmm::unmap(first_va) || vmm::protect(first_va, vmm::PageFlags::None))
        fixture_fail("generic arena mutation");
    // Borrowed view pins the mapping; no hardware producer or other driver
    // can enter the fixture while the native reservation remains held.
    if (!fixture_count(regs.write)) fixture_fail("documented no-eventfd counter");
    if (!return_view(lease, map, view)) fixture_fail("view return");
    regs = {};
    if (return_view(lease, map, view) || unmap_fixture(lease, map, kPage - 1) ||
        !unmap_fixture(lease, map, kPage) || vmm::translate(first_va) != ~0ull ||
        borrow_view(lease, map, Access::ReadWrite, rejected_view, regs) || regs.read || regs.write)
        fixture_fail("strict teardown/stale view");

    MapLease second{};
    ViewLease second_view{};
    // Exercise original byte-length tracking and a fresh RO VA/permissions
    // without touching a register through this second mapping.
    if (!map_fixture(lease, 3, 17, Access::ReadOnly, Cache::Uncached, second) ||
        !borrow_view(lease, second, Access::ReadOnly, second_view, regs) || !regs.read || regs.write)
        fixture_fail("read-only remap");
    const uint64_t second_va = reinterpret_cast<uint64_t>(regs.read) - 3;
    if (first_va == second_va || unmap_fixture(lease, second, 17) ||
        !return_view(lease, second, second_view) ||
        !unmap_fixture(lease, second, 17) || vmm::translate(second_va) != ~0ull ||
        !release_fixture(lease) || release_fixture(lease) ||
        map_fixture(lease, 0, kPage, Access::ReadWrite, Cache::Uncached, rejected))
        fixture_fail("retired VA/lease/release");
    term::write("[owned-mmio] fixture BAR0 UC RW NX, benign count 0->1, strict teardown verified\n");
}

} // namespace neko::device_mmio
#endif
