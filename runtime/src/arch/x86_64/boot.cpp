// x86_64 entry point. Limine loads the ELF in the higher half, already in long mode
// with paging, a GDT and a 64 KiB stack, then jumps to kmain().
//
// kmain:      serial → GDT/IDT → buddy allocator → own page tables → heap → kernel stack (guarded)
// kmain_main: (on the new stack) console → ACPI/APIC → PCI → initrd → platform.drv → C# static init → [Irq] → sti → SMP → drivers → C# [KernelEntry]
#include <limine.h>

#include "arch.hpp"
#include "deadline_timer_internal.hpp"
#include "device_mmio_internal.hpp"
#include <neko/deadline_timer.hpp>

#include <neko/block.hpp>
#include <neko/display.hpp>
#include <neko/firmware_boot.hpp>
#include <neko/system_facts.hpp>
#include <neko/input.hpp>
#include <neko/pci.hpp>
#include <neko/process.hpp>
#include <neko/sched.hpp>
#include <neko/smp.hpp>
#include <neko/speaker.hpp>
#include <neko/splash.hpp>
#include <neko/vfs.hpp>

#ifndef NEKO_HEAP_SIZE
#define NEKO_HEAP_SIZE (4u * 1024 * 1024)  // initial heap; it grows on demand
#endif

constexpr size_t kKernelStackSize = 64 * 1024;

namespace {

// ---- Limine requests (must stay in the .limine_requests* sections, see linker.ld)

__attribute__((used, section(".limine_requests_start")))
volatile uint64_t limine_requests_start[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests")))
volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(3);

__attribute__((used, section(".limine_requests")))
volatile limine_framebuffer_request framebuffer_request = {.id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_memmap_request memmap_request = {.id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_hhdm_request hhdm_request = {.id = LIMINE_HHDM_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_bootloader_info_request bootloader_info_request = {.id = LIMINE_BOOTLOADER_INFO_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_firmware_type_request firmware_type_request = {.id = LIMINE_FIRMWARE_TYPE_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_executable_cmdline_request cmdline_request = {.id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_rsdp_request rsdp_request = {.id = LIMINE_RSDP_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_smbios_request smbios_request = {.id = LIMINE_SMBIOS_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_executable_address_request executable_address_request = {.id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_mp_request mp_request = {.id = LIMINE_MP_REQUEST_ID, .revision = 0, .response = nullptr, .flags = 0};

__attribute__((used, section(".limine_requests")))
volatile limine_module_request module_request = {.id = LIMINE_MODULE_REQUEST_ID, .revision = 0, .response = nullptr,
                                                 .internal_module_count = 0, .internal_modules = nullptr};

__attribute__((used, section(".limine_requests_end")))
volatile uint64_t limine_requests_end[] = LIMINE_REQUESTS_END_MARKER;

neko::BootInfo g_info;
neko::sysinfo::FirmwareBoot g_firmware_boot = neko::sysinfo::FirmwareBoot::Unknown;

const uint8_t* cstr(const char* s) { return reinterpret_cast<const uint8_t*>(s ? s : ""); }

neko::vmm::MemoryRange g_ranges[256];
size_t g_range_count = 0;

// Physical memory → buddy allocator; RAM ranges → list for the HHDM of our page tables.
void init_physical_memory() {
    if (!hhdm_request.response || !memmap_request.response) neko::panic("bootloader gave no HHDM or memory map");

    const uint64_t hhdm = hhdm_request.response->offset;
    g_info.HhdmOffset = hhdm;
    neko::pmm::init(hhdm);

    auto* map = memmap_request.response;
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    // The complete Limine inventory is lost when reclaiming bootloader
    // storage; retain an immutable bounded copy for the dedicated fixture.
    neko::device_mmio::capture_boot_inventory(map);
#endif
    g_info.MemoryMapEntries = map->entry_count;

    for (uint64_t i = 0; i < map->entry_count; ++i) {
        limine_memmap_entry* e = map->entries[i];
        bool ram = false;
        switch (e->type) {  // RAM only; reserved ranges and MMIO holes are not memory
            case LIMINE_MEMMAP_USABLE:
            case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
            case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
            case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
            case LIMINE_MEMMAP_ACPI_NVS:
                g_info.TotalMemory += e->length;
                ram = true;
                break;
        }
        if ((ram || e->type == LIMINE_MEMMAP_FRAMEBUFFER) && g_range_count < 256)
            g_ranges[g_range_count++] = {e->base, e->length, e->type == LIMINE_MEMMAP_FRAMEBUFFER};
        if (e->type != LIMINE_MEMMAP_USABLE) continue;
        g_info.UsableMemory += e->length;

        uint64_t base = e->base, length = e->length;
        if (base == 0) {  // keep physical page 0 unused so null stays invalid
            if (length <= neko::pmm::kPageSize) continue;
            base += neko::pmm::kPageSize;
            length -= neko::pmm::kPageSize;
        }
        neko::pmm::add_region(reinterpret_cast<void*>(base + hhdm), length);
    }
}

void init_virtual_memory() {
    if (!executable_address_request.response) neko::panic("bootloader did not report the kernel's physical address");
    neko::vmm::init(g_info.HhdmOffset, executable_address_request.response->physical_base, g_ranges, g_range_count);
    neko::heap::set_grower(neko::vmm::grow_heap);
    if (!neko::vmm::grow_heap(NEKO_HEAP_SIZE)) neko::panic("not enough memory for the kernel heap");
}

void init_framebuffer() {
    auto* res = framebuffer_request.response;
    if (!res || res->framebuffer_count == 0) return;
    limine_framebuffer* fb = res->framebuffers[0];
    g_info.Screen.Address = static_cast<uint32_t*>(fb->address);
    g_info.Screen.Width = fb->width;
    g_info.Screen.Height = fb->height;
    g_info.Screen.Pitch = fb->pitch;
    g_info.Screen.Bpp = fb->bpp;
}

// Copied out of the bootloader's memory, which is handed to the page allocator later.
char g_bootloader_name[64], g_bootloader_version[64], g_cmdline[256];

void init_strings() {
    // Snapshot the firmware type before reclaiming Limine response pages.
    using Firmware = neko::sysinfo::FirmwareBoot;
    if (auto* fw = firmware_type_request.response) {
        switch (fw->firmware_type) {
            case LIMINE_FIRMWARE_TYPE_X86BIOS: g_firmware_boot = Firmware::Bios; break;
            case LIMINE_FIRMWARE_TYPE_EFI32: g_firmware_boot = Firmware::Efi32; break;
            case LIMINE_FIRMWARE_TYPE_EFI64: g_firmware_boot = Firmware::Efi64; break;
            default: g_firmware_boot = Firmware::Other; break;
        }
    }
    auto* info = bootloader_info_request.response;
    neko::str::copy(g_bootloader_name, info ? info->name : "unknown", sizeof(g_bootloader_name));
    neko::str::copy(g_bootloader_version, info ? info->version : "", sizeof(g_bootloader_version));
    auto* cmd = cmdline_request.response;
    neko::str::copy(g_cmdline, cmd ? cmd->cmdline : "", sizeof(g_cmdline));
    g_info.BootloaderName = cstr(g_bootloader_name);
    g_info.BootloaderVersion = cstr(g_bootloader_version);
    g_info.CommandLine = cstr(g_cmdline);
}

// "Bootloader reclaimable" memory (Limine's page tables, stacks, responses) once nothing needs it:
// our own tables, GDT, IDT and stacks are in use, every AP runs on its own stack, the strings are
// copied and the modules (initrd) live in a different region type.
uint64_t reclaim_bootloader_memory() {
    auto* map = memmap_request.response;
    if (!map || neko::smp::online_count() < neko::arch::smp_started()) return 0;
    struct Range { uint64_t base, length; } ranges[64];
    uint32_t n = 0;
    for (uint64_t i = 0; i < map->entry_count && n < 64; ++i) {  // copy first: the map itself is in there
        limine_memmap_entry* e = map->entries[i];
        if (e->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE && e->base != 0) ranges[n++] = {e->base, e->length};
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        neko::pmm::add_region(reinterpret_cast<void*>(ranges[i].base + g_info.HhdmOffset), ranges[i].length);
        total += ranges[i].length;
    }
    g_info.UsableMemory += total;
    return total;
}

using Constructor = void (*)();
extern "C" Constructor __init_array_start[];
extern "C" Constructor __init_array_end[];

// Modules from limine.conf: the initrd (/boot/initrd.tar) is unpacked into the VFS; any other
// module becomes /bin/NAME.
void init_modules() {
    neko::vfs::init();
    auto* res = module_request.response;
    if (!res) return;
    for (uint64_t i = 0; i < res->module_count; ++i) {
        limine_file* f = res->modules[i];
        neko::vfs::add_module(f->path, f->address, f->size);
    }
}

// Explicit integration profiles only. Do not map or program HPET in ordinary
// boots, even if ACPI advertises a comparator. Verify the complete physical
// page against the original Limine memory inventory, not truncated RAM list.
bool boot_token(const char* wanted) {
    const char* cursor = g_cmdline;
    const auto separator = [](char c) { return c == ' ' || c == '\t'; };
    while (*cursor) {
        if (separator(*cursor)) { ++cursor; continue; }
        const char* start = cursor;
        while (*cursor && !separator(*cursor)) ++cursor;
        size_t length = size_t(cursor - start);
        if (neko::str::length(wanted) == length && !neko::mem::compare(wanted, start, length)) return true;
    }
    return false;
}
bool deadline_aperture_unclaimed(uint64_t phys) {
    auto* map = memmap_request.response;
    if (!map || !phys || (phys & 4095) || phys > ~uint64_t(0) - 4096 ||
        map->entry_count > 4096) return false;
    for (uint64_t i = 0; i < map->entry_count; ++i) {
        const auto* e = map->entries[i];
        if (!e || e->length > ~uint64_t(0) - e->base) return false;
        // An ACPI-attested MMIO hole or reserved range is not PMM-owned RAM.
        // Reject every overlapping usable/reclaimable/ACPI/kernel/framebuffer
        // or unrecognized range, even if another firmware entry says reserved.
        if (e->length && e->base < phys + 4096 && e->base + e->length > phys &&
            e->type != LIMINE_MEMMAP_RESERVED) return false;
    }
    return true;
}
void deadline_integration_profile() {
    using namespace neko;
    using deadline::arch::Profile;
    if (!sysinfo::integration_test_requested()) return;
    const bool present = boot_token("deadline-test"), absent = boot_token("deadline-absent-test"),
               no_fsb = boot_token("deadline-no-fsb-test");
    if (!present && !absent && !no_fsb) {
        if (deadline::info().state != deadline::State::Disabled) power::test_exit(1);
        term::write("deadline: inactive (default)\n");
        return;
    }
    if (unsigned(present) + unsigned(absent) + unsigned(no_fsb) != 1) power::test_exit(1);
    const auto hpet = deadline::arch::hpet_description();
    const Profile profile = present ? Profile::Present : absent ? Profile::Absent : Profile::NoFsb;
    const char* label = present ? "deadline-test" : absent ? "deadline-absent-test" : "deadline-no-fsb-test";
    const bool ok = deadline::arch::selftest(profile, g_info.HhdmOffset,
                                            hpet.present && deadline_aperture_unclaimed(hpet.phys));
    term::write(label); term::write(ok ? ": PASS\n" : ": FAIL\n");
    if (!ok) power::test_exit(1);
}

void init_interrupts() {
    neko::arch::MadtInfo madt;
    void* rsdp = rsdp_request.response ? rsdp_request.response->address : nullptr;
    if (!neko::arch::acpi_init(rsdp, g_info.HhdmOffset, madt)) {
        neko::term::write("[neko] \x1b[93mwarning:\x1b[0m no ACPI MADT — timer and IRQs are unavailable\n");
        return;
    }
    neko::arch::apic_init(madt);
}

}  // namespace

namespace neko::platform {
void stop_after_panic() { cpu::halt_forever(); }
}  // namespace neko::platform

namespace {

[[noreturn]] void kmain_main();

[[noreturn]] void switch_stack(uint64_t top, void (*next)()) {
    __asm__ volatile(
        "mov %0, %%rsp\n\t"
        "xor %%ebp, %%ebp\n\t"  // end of the frame-pointer chain for stack traces
        "call *%1\n\t"
        "ud2"
        :
        : "r"(top), "r"(next)
        : "memory");
    __builtin_unreachable();
}

uint64_t g_kernel_stack_top = 0;

[[noreturn]] void kmain_main() {
    neko::sched::init(g_kernel_stack_top, kKernelStackSize);
    init_framebuffer();
    init_strings();
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (boot_token("test") && boot_token("owned-mmio-test"))
        neko::device_mmio::enable_fixture_profile();
#endif
    neko::log::configure(g_cmdline);
    g_info.Hosted = false;

    bool screen = neko::console::init(g_info.Screen);
    neko::speaker::configure(g_cmdline);
    neko::splash::begin(g_cmdline);  // the boot log goes on underneath; it is shown when the splash ends
    neko::splash::step("Memory and paging", 8);
    neko::term::write("[neko] runtime: x86_64, Limine protocol, ");
    neko::term::write(screen ? "framebuffer console\n" : "serial only (no framebuffer)\n");

    auto vm = neko::vmm::stats();
    neko::term::write("[neko] paging: own tables, NX ");
    neko::term::write(vm.nx ? "on" : "off");
    neko::term::write(", framebuffer ");
    neko::term::write(vm.write_combining ? "write-combining" : "uncached");
    neko::term::write(", kernel stack with guard page");
    neko::term::write(vm.global_pages ? ", global kernel pages\n" : "\n");

    neko::splash::step("Interrupts", 12);
    init_interrupts();
    if (const auto* smbios=smbios_request.response)
        neko::system_facts::capture_chassis(reinterpret_cast<uint64_t>(smbios->entry_32),
                                             reinterpret_cast<uint64_t>(smbios->entry_64),g_info.HhdmOffset,
                                             g_ranges,g_range_count);
    neko::splash::step("PCI devices", 16);
    neko::pci::init();
    neko::term::write("[neko] PCI: ");
    neko::term::write_udec(neko::pci::count());
    neko::term::write(neko::pci::uses_ecam() ? " device(s), ECAM (MCFG)\n" : " device(s), legacy port I/O\n");
    neko::splash::step("Initial RAM disk", 20);
    init_modules();
    neko::drivers::early_init();

    // Dynamic initialisers of generated static fields, then [Irq] handler registration.
    for (Constructor* c = __init_array_start; c != __init_array_end; ++c) (*c)();
    neko_kernel_init();
    neko::cpu::enable_interrupts();

    neko::splash::step("Waking up the other processors", 26);
    if (neko::sysinfo::apic_available()) neko::arch::smp_start(mp_request.response);
    neko::splash::animate();
    neko::term::write("[neko] SMP: ");
    neko::term::write_udec(neko::smp::online_count());
    neko::term::write(" of ");
    neko::term::write_udec(mp_request.response ? mp_request.response->cpu_count : 1);
    neko::term::write(" CPU(s) online\n");
#if defined(NEKO_PANIC_EARLY_FIXTURE) && NEKO_PANIC_EARLY_FIXTURE
    // A separate closed TCG test image, never ordinary boot. No AP stress,
    // no deliberately held locks, no controller action or success exit:
    // exercise the actual normal, non-returning software panic.
    if (!boot_token("test") || !boot_token("panic-early-test") || !boot_token("nosound") ||
        !mp_request.response || mp_request.response->cpu_count != 1 ||
        neko::smp::online_count() != 1 || neko::serial::health().state != neko::serial::TxState::Ready) {
        neko::serial::write("\n[panic-fixture] REFUSED: invalid profile or no native serial\n");
        neko::cpu::halt_forever();
    }
    {
        constexpr uint8_t marker[] = "\n[panic-fixture] invoking intentional kernel panic\n";
        if (neko::serial::write_bounded(marker, sizeof(marker) - 1, true).status != neko::serial::TxStatus::Drained)
            neko::cpu::halt_forever();
        neko::crash::panic_at("intentional early serial diagnostic test", nullptr, 0, nullptr);
    }
#endif
    deadline_integration_profile();
    neko::block::start_writeback();      // the block cache writes dirty lines back in the background
    neko::display::init(g_info.Screen);  // /dev/fb0: the bootloader's framebuffer (bootfb driver)
    neko::input::init();                 // /dev/input
    neko::splash::step("Drivers: disks, USB, network, display", 32);
    neko::drivers::init();  // needs interrupts (completion IRQs) and the VFS (/dev nodes)
#if defined(NEKO_MMIO_FIXTURE) && NEKO_MMIO_FIXTURE
    if (boot_token("test") && boot_token("owned-mmio-test")) {
        if (!mp_request.response || mp_request.response->cpu_count != neko::smp::online_count()) {
            neko::term::write("[owned-mmio] FAIL: not every firmware CPU is online\n");
            neko::power::test_exit(1);
        }
        neko::device_mmio::run_fixture_profile();
    }
#endif
    uint64_t reclaimed = reclaim_bootloader_memory();
    neko::term::write("[neko] reclaimed ");
    neko::term::write_size(reclaimed);
    neko::term::write(" of bootloader memory\n");
    neko::term::write("[neko] user mode: syscall/sysret, SMEP ");
    neko::term::write(neko::arch::smep_enabled() ? "on" : "off");
    neko::term::write(", SMAP ");
    neko::term::write(neko::arch::smap_enabled() ? "on" : "off");
    neko::term::write("\n");

    neko::term::write("[neko] heap ");
    neko::term::write_size(neko::heap::total_bytes());
    neko::term::write(" (grows on demand), ");
    neko::term::write_udec(neko::pmm::free_pages());
    neko::term::write(" free pages, ");
    neko::term::write_udec(neko::sysinfo::cpu_count());
    neko::term::write(" CPU(s) @ ");
    neko::term::write_udec(neko::sysinfo::cpu_mhz());
    neko::term::write(" MHz — entering C# kernel\n");

    neko::splash::step("Starting the kernel", 50);
    neko_kernel_main(&g_info);

    neko::term::write("[neko] kernel entry returned, halting\n");
    neko::cpu::halt_forever();
}

}  // namespace

neko::sysinfo::FirmwareBoot neko::sysinfo::firmware_boot() { return g_firmware_boot; }

bool neko::sysinfo::integration_test_requested() {
    // Match BootArguments.Parse precisely: tokens separated by space or tab.
    const char* cursor = g_cmdline;
    const auto separator = [](char c) { return c == ' ' || c == '\t'; };
    while (*cursor) {
        if (separator(*cursor)) {
            ++cursor;
            continue;
        }
        const char* start = cursor;
        while (*cursor && !separator(*cursor)) ++cursor;
        if (cursor - start == 4 && start[0] == 't' && start[1] == 'e' &&
            start[2] == 's' && start[3] == 't') return true;
    }
    return false;
}

extern "C" NEKO_NORETURN void kmain() {
    neko::serial::init();
    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) neko::panic("bootloader does not support Limine base revision 3");

    neko::arch::gdt_init(0);
    neko::arch::percpu_init_bsp();
    neko::arch::idt_init();
    neko::arch::syscall_init_this_cpu();
    init_physical_memory();
    init_virtual_memory();
    neko::arch::enable_smep_smap();

    uint64_t stack = neko::vmm::create_stack(kKernelStackSize);
    if (!stack) neko::panic("cannot allocate the kernel stack");
    g_kernel_stack_top = stack;
    switch_stack(stack, kmain_main);
}
