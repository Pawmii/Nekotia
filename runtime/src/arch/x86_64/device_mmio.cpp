// Dedicated native MMIO owner foundation. Stage 1: immutable firmware/PCI
// provenance and a separate typed fixture-only owner identity. No mapping
// service or register access is invoked until the guarded VMM arena is ready.
// This code is absent from normal production builds.
#include "device_mmio_internal.hpp"

#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
#include <limine.h>
#include <neko/runtime.hpp>
#include <neko/cc_platform.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/pci.hpp>
#include <neko/process.hpp>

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

enum class ClaimResult : uint8_t { Reserved, FirmwareActiveDma, DecodeDisabled, Denied };
struct OwnerLease { uint64_t generation; };
struct OwnerRecord {
    uint64_t generation, reservation;
    pci::FixtureBarFact bar;
    uint32_t mappings; // future actual VMM mapping/pending references
    bool quarantined;
};
OwnerRecord owner{};
uint64_t next_generation = 1;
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

void abandon(const pci::FixtureBarFact& fact, uint64_t reservation) {
    // No mapping exists at this stage. If software exclusion cannot be
    // relinquished correctly, retain a quarantined record rather than
    // forgetting the still-live reservation.
    if (!pci::release_reservation(fact.index, &reservation_identity,
                                  pci::ReservationPurpose::Preattach, reservation))
        owner = {0, reservation, fact, 0, true};
}

// Stage 2 will call these helpers solely in the boot fixture before userspace
// starts, and attach actual guarded VMM mapping references to this record.
[[maybe_unused]] ClaimResult claim_fixture(OwnerLease& lease, uint32_t& observed_command) {
    sync::MutexGuard guard(owner_lock);
    if (owner.generation || owner.reservation || owner.quarantined || lease.generation ||
        !profile_enabled || proc::current() || proc::count() ||
        !pci::fixture_verify_pci_inventory()) return ClaimResult::Denied;

    uint32_t fixture = pci::kMaxDevices;
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (d && d->vendor_id == 0x1b36 && d->device_id == 0x0005) {
            if (fixture != pci::kMaxDevices) return ClaimResult::Denied;
            fixture = i;
        }
    }
    pci::FixtureBarFact fact{};
    if (fixture >= pci::count() || !pci::fixture_bar_fact(fixture, fact) ||
        !physical_unclaimed(fact.base, fact.bytes)) return ClaimResult::Denied;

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
        return ClaimResult::Denied;
    }
    if (!token || !pci::fixture_bar_fact(fixture, after) || !same_bar(fact, after) ||
        (fact.command & 4u) || !pci::reservation_current(fixture, &reservation_identity,
                                                        pci::ReservationPurpose::Preattach, token)) {
        if (token) abandon(fact, token);
        return ClaimResult::Denied;
    }
    if (!(fact.command & 2u)) { // firmware didn't enable memory decoding
        abandon(fact, token);
        observed_command = fact.command;
        return ClaimResult::DecodeDisabled; // never set MEM, even in this fixture
    }
    if (!next_generation || next_generation == ~uint64_t(0)) {
        abandon(fact, token);
        return ClaimResult::Denied;
    }

    owner = {next_generation++, token, fact, 0, false};
    lease = {owner.generation};
    observed_command = fact.command;
    return ClaimResult::Reserved;
}

[[maybe_unused]] bool release_fixture(OwnerLease lease) {
    sync::MutexGuard guard(owner_lock);
    if (!matches(lease) || owner.mappings) return false;
    // No premature release when hardware/display/config identity has
    // changed. Stage 2 additionally requires full strict MMIO TLB teardown.
    if (!current_locked(lease) ||
        !pci::release_reservation(owner.bar.index, &reservation_identity,
                                  pci::ReservationPurpose::Preattach, owner.reservation)) {
        owner.quarantined = true;
        return false;
    }
    owner = {};
    return true;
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

} // namespace neko::device_mmio
#endif
