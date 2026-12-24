// Native transport for the portable RM code. No hardware DMA, display takeover or register writes.
#include "../module.hpp"
#include <neko/firmware_boot.hpp>
#include <neko/capability.hpp>
#include <neko/user_pin.hpp>
#include "bridge.h"
#include "port.h"
#include "pages.h"
#include "rm_start.h"
#include "rm_start_hal.h"
#include "pci.h"
#include "irq.h"
#include "gsp_stage.h"
#include "mmio.h"
#include "bindata.h"
#include "log.h"
#include "registry_boot.h"
#include "dma_domain.h"
#include "adapter_state.h"
#include "nvlink_os_bridge.h"
#include "file_state.h"
#include "spdm_os.h"
#include "spdm_x509_os.h"
#include "dma_topology.h"
#include "process_os.h"
#include "screen_os.h"
#include "platform_os.h"
#include "cc_platform.h"
#include "caps_os.h"
#include "sys_platform.h"
#include "rng_os.h"
#include "memory_stats_os.h"
#include "acpi_namespace_os.h"
#include "optional_platform_os.h"
#include "trace_os.h"
#include "cache_os.h"
#include "device_facts_os.h"
#include "temp_file_os.h"

using namespace neko;

// Distinguish interrupt dispatch from ordinary code with interrupts masked.
// The scheduler adopts the boot thread before driver load; exc::state also
// has a pre-scheduler fallback. Fatal NMI/CPU exceptions do not call the RM.
extern "C" int neko_nv_in_irq() { return exc::state()->irq_depth != 0; }

extern "C" void neko_nv_log_number(uint32_t value) { term::write_dec(value); }
extern "C" void neko_nv_log(const char* message) { term::write(message); }

namespace {
struct Adapter {
    uint32_t index;
    NvChip chip;
    NekoNvDmaRequirement dma;
    NekoNvAdapterState* state;
};
Adapter adapters[pci::kMaxDevices];
uint32_t count, verified_firmware;
// This is only the actually published control/probe lifecycle. Per-device
// probe results and firmware verification have separate diagnostics.
enum class PublishedStage : uint32_t { NotPublished = 0, ProbeControlOnly = 1 };
PublishedStage published_stage = PublishedStage::NotPublished;

bool stop_prerequisites() {
    // Before control publication only: stop temporary-file admission and
    // insist that the actual native owners have drained every handle.
    if (!neko_nv_temp_files_stop()) return false;
    bool ok = neko_nv_caps_stop();
    ok &= neko_nv_hal_stop();
    ok &= neko_nv_log_stop();
    ok &= neko_nv_registry_stop();
    neko_nv_thread_state_stop();
    return ok;
}

bool start_prerequisites() {
    if (!neko_nv_thread_state_start()) return false;
    term::write("[nvidia] upstream RM thread-state database and TLS allocated (full RM not initialized)\n");
    if (!neko_nv_registry_start()) {
        neko_nv_thread_state_stop();
        return false;
    }
    if (!neko_nv_log_start()) {
        neko_nv_registry_stop();
        neko_nv_thread_state_stop();
        return false;
    }
    neko_nv_log_apply_registry();
    term::write("[nvidia] upstream RM registry, NVLog and debug initialized (full RM not initialized)\n");
    if (!neko_nv_hal_start()) {
        neko_nv_log_stop();
        neko_nv_registry_stop();
        neko_nv_thread_state_stop();
        return false;
    }
    term::write("[nvidia] upstream private NVOC GA106 HAL identification catalog allocated (no registered engine HAL)\n");
    if (!neko_nv_caps_start()) {
        term::write("[nvidia] system capability metadata registration unavailable; RM startup remains blocked\n");
        neko_nv_hal_stop();
        neko_nv_log_stop();
        neko_nv_registry_stop();
        neko_nv_thread_state_stop();
        return false;
    }
    term::write("[nvidia] upstream RM system read-only capability metadata registered; no capability FD or native credential grant\n");
    if (!neko_nv_temp_files_start()) {
        neko_nv_caps_stop();
        neko_nv_hal_stop();
        neko_nv_log_stop();
        neko_nv_registry_stop();
        neko_nv_thread_state_stop();
        return false;
    }
    return true;
}

bool check_prerequisites() {
    if (!neko_nv_thread_state_check() || !neko_nv_registry_check() || !neko_nv_log_check() || !neko_nv_hal_check() ||
        !neko_nv_nvlink_check() || !neko_nv_process_kernel_check() || !neko_nv_caps_check() ||
        !neko_nv_temp_files_restart_check() || !neko_nv_temp_files_check() ||
        !neko_nv_caps_handoff_check())
        return false;
    term::write("[nvidia] upstream NVLink empty init/unload passed (no fabric enabled)\n");
    return true;
}

int64_t capability_fixture(uint64_t arg) {
    // Integration-only and harmless. The caller may supply an existing
    // descriptor for a rejection check (fd+1), never an authority, identity,
    // user pointer or capability for issuance. A temporary File reference
    // is acquired under the actual current fd-table lock; no slot changes.
    if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
    vfs::File* untrusted = nullptr;
    if (arg) {
        const uint64_t fd = arg - 1;
        auto* p = proc::fd_current();
        if (!p || fd >= proc::kMaxFiles) return proc::kErrBadFd;
        {
            sync::ScopedLock guard(p->lock);
            untrusted = vfs::try_dup(p->files[fd]);
        }
        if (!untrusted) return proc::kErrBadFd;
    }
    vfs::File* metadata = nullptr;
    // Verify the genuine registered metadata tree before opening an exact
    // file for the negative type test. No metadata descriptor is a grant.
    if (!neko_nv_caps_check() ||
        vfs::open("/proc/driver/nvidia/capabilities/mig/config", vfs::kRead, metadata) < 0) {
        vfs::close(untrusted);
        return proc::kErrIo;
    }
    bool ok = capability::fixture_check(metadata, untrusted);
    vfs::close(metadata);
    vfs::close(untrusted); // only our extra reference, never the caller's fd
    return ok ? 1 : proc::kErrIo;
}

void probe(Adapter& adapter, const pci::Device& d) {
    term::write("[nvidia] PCI 10de:");
    term::write_hex(d.device_id);
    // Only read an already enabled, memory-backed BAR0 on the initial GA106 target.
    uint32_t offset = neko_nv_boot_offset();
    if (d.device_id != 0x2504 || !(pci::read16(adapter.index, 4) & 2) ||
        !d.bar_address[0] || (d.bar_flags[0] & pci::kBarIo) || d.bar_size[0] < pmm::kPageSize ||
        offset > pmm::kPageSize - sizeof(uint32_t)) {
        term::write(" (PCI only)\n");
        return;
    }
    const void* mapped = neko_nv_mmio_probe_map(d.bar_address[0], pmm::kPageSize);
    if (!mapped) {
        term::write(" (BAR0 mapping unavailable)\n");
        return;
    }
    auto* regs = static_cast<const volatile uint32_t*>(mapped);
    const uint32_t boot = regs[offset / sizeof(uint32_t)];
    if (!neko_nv_mmio_probe_unmap(mapped, pmm::kPageSize)) {
        term::write(" (BAR0 unmap failed)\n");
        return;
    }
    if (!neko_nv_chip(boot, &adapter.chip)) {
        term::write(" (unrecognized BOOT42)\n");
        return;
    }
    if (adapter.chip.id == 0x176 && !neko_nv_hal_match_ga106(boot)) {
        adapter.chip = {};
        term::write(" (vendor GA106 HAL identification failed)\n");
        return;
    }
    term::write(" chip ");
    term::write_hex(adapter.chip.id);
    term::write("\n");
    if (adapter.chip.id == 0x176) {
        adapter.state = neko_nv_adapter_create(adapter.index, boot);
        if (!adapter.state)
            term::write("[nvidia] GA106 probe state unavailable; no RM adapter bound\n");
        if (neko_nv_dma_report_ga106(d.segment, d.bus, d.device, d.function, adapter.chip.id, &adapter.dma)) {
            term::write("[nvidia] DMA width requirement ");
            term::write_dec(adapter.dma.architecture_bits);
            term::write(" bits; ownership/domain unknown, DMA disabled\n");
        }
    }
}
} // namespace

int64_t driver_load() {
    term::write("[nvidia] Open RM ");
    term::write(neko_nv_version());
    term::write(" (probe and native startup prerequisites only)\n");
    // Before any future real sysConstruct/static-config consumer, require
    // neko_nv_acpi_static_config_ready() (native service, known platform
    // facts and CC readiness). Unknown
    // facts or active CC leave only the existing software-only, read-only
    // probe/prerequisite path available; Boolean callbacks are not proof
    // of absence unless the latter gate independently establishes it.
    if (!neko_nv_cc_platform_start()) return proc::kErrIo;
    const int static_config = neko_nv_acpi_static_config_check();
    if (static_config < 0) return proc::kErrIo;
    if (static_config)
        term::write("[nvidia] upstream static-config calculated on private snapshot; no OBJSYS or power policy activated\n");
    else
        term::write("[nvidia] upstream static-config preflight blocked by required platform/CC facts\n");
    if (neko_nv_acpi_namespace_report() == NEKO_NV_ACPI_NAMESPACE_UNAVAILABLE)
        term::write("[nvidia] ACPI namespace service unavailable in native table-only profile; physical battery slot unknown\n");
    else
        term::write("[nvidia] ACPI namespace profile changed; no supported native method service\n");
    if (!neko_nv_port_start()) return proc::kErrNoMemory;
    term::write("[nvidia] NVPort and RM control event lock initialized\n");
    if (!start_prerequisites()) {
        neko_nv_port_stop();
        return proc::kErrIo;
    }
    // Test the pinned upstream lifecycles before publication only. Registry,
    // thread-state and NvLog must be independently destroyed and recreated.
    if (sysinfo::integration_test_requested()) {
        bool checked = vfs::owned_namespace_check() && check_prerequisites();
        bool stopped = stop_prerequisites();
        if (!checked || !stopped || !start_prerequisites()) {
            neko_nv_port_stop();
            return proc::kErrIo;
        }
        if (!check_prerequisites()) {
            stop_prerequisites();
            neko_nv_port_stop();
            return proc::kErrIo;
        }
        term::write("[nvidia] upstream thread-state/TLS shutdown and restart passed (registry and NvLog included)\n");
        term::write("[nvidia] protected namespace and system capability metadata unregister/restart passed\n");
        term::write("[nvidia] actual root-only capability metadata handoff and vendor child re-registration passed; no capability grant\n");
    }
    for (uint32_t i = 0; i < pci::count(); ++i) {
        const auto* d = pci::get(i);
        if (!neko_nv_match(d->class_code, d->subclass, d->vendor_id, d->device_id,
                           d->subsystem_vendor, d->subsystem_id)) continue;
        auto& adapter = adapters[count++];
        adapter.index = i;
        probe(adapter, *d);
    }
    // Preflight the two files independently of device presence. This also runs
    // in QEMU. The RM must revalidate each newly opened snapshot on real use.
    verified_firmware = neko_nv_verify_ga10x();
    // Clients can negotiate the ABI even when no GPU is installed.
    auto result = neko_nv_create_control_device();
    if (result < 0) {
        for (uint32_t i = 0; i < count; ++i) {
            if (adapters[i].state) neko_nv_adapter_destroy(adapters[i].state);
            adapters[i].state = nullptr;
        }
        stop_prerequisites();
        neko_nv_port_stop();
    }
    if (result == 0) published_stage = PublishedStage::ProbeControlOnly;
    return result;
}

int64_t driver_unload() {
    return proc::kErrBusy; // /dev/nvidiactl holds pointers into this module.
}

int64_t driver_ioctl(uint64_t request, uint64_t arg) {
    switch (request) {
        case drivers::kVersion: return drivers::kAbi;
        case drivers::kMatches: return count;
        case drivers::kPciId:
            if (arg >= count) return proc::kErrBadArgument;
            return 0x10de0000u | pci::get(adapters[arg].index)->device_id;
        case 0xd020:
            if (arg >= count) return proc::kErrBadArgument;
            return adapters[arg].chip.id ? int64_t(adapters[arg].chip.id) : proc::kErrNotSupported;
        case 0xd021: return verified_firmware;
        case 0xd022: return neko_nv_port_check() ? 1 : proc::kErrIo;
        case 0xd023: return neko_nv_pages_check() ? 1 : proc::kErrIo;
        case 0xd024: return neko_nv_pci_check() ? 1 : proc::kErrIo;
        case 0xd025: return neko_nv_thread_state_check() ? 1 : proc::kErrIo;
        case 0xd026: {
            int result = neko_nv_gsp_stage_check();
            return result < 0 ? proc::kErrIo : result;
        }
        case 0xd027: return neko_nv_firmware_boot();
        case 0xd028: return neko_nv_user_copy_check(reinterpret_cast<void*>(arg)) ? 1 : proc::kErrBadAddress;
        case 0xd029: return arg <= 1 && neko_nv_mmio_check(arg == 1) ? 1 : proc::kErrIo;
        case 0xd02a: {
            int result = neko_nv_bindata_stage_check();
            return result < 0 ? proc::kErrIo : result;
        }
        case 0xd02b: return neko_nv_registry_check() ? 1 : proc::kErrIo;
        case 0xd02c: return neko_nv_log_check() ? 1 : proc::kErrIo;
        case 0xd02d:
            if (arg == UINT64_MAX) return neko_nv_adapter_conversion_check() ? 1 : proc::kErrIo;
            if (arg >= count) return proc::kErrBadArgument;
            if (!adapters[arg].state) return proc::kErrNotSupported;
            return neko_nv_adapter_state_check(adapters[arg].state) ? 1 : proc::kErrIo;
        case 0xd02e: return neko_nv_spdm_check() ? 1 : proc::kErrIo;
        case 0xd02f: return neko_nv_ctl_checks(static_cast<int64_t>(arg));
        case 0xd030:
            if (arg > 2) return proc::kErrBadArgument;
            return neko_nv_dma_topology_check(static_cast<int>(arg)) ? 1 : proc::kErrIo;
        case 0xd031: return neko_nv_ctl_pid_ref(static_cast<int32_t>(static_cast<uint32_t>(arg)),
                                               static_cast<uint32_t>(arg >> 32));
        case 0xd032: return neko_nv_process_info(arg);
        case 0xd033:
            if (!neko_nv_screen_check()) return proc::kErrIo;
            for (uint32_t i = 0; i < count; ++i)
                if (adapters[i].state && !neko_nv_screen_check_adapter(adapters[i].state))
                    return proc::kErrIo;
            return 1;
        case 0xd034: return neko_nv_hal_check() ? 1 : proc::kErrIo;
        case 0xd035: return neko_nv_platform_check() ? 1 : proc::kErrIo;
        case 0xd036: return neko_nv_cc_platform_check() ? 1 : proc::kErrIo;
        case 0xd037:
            if (!arg) return neko_nv_caps_check() ? 1 : proc::kErrIo;
            return neko_nv_caps_metadata_fd(arg - 1);
        case 0xd038:
            if (arg > 2) return proc::kErrBadArgument;
            return neko_nv_pci_reservation_check(static_cast<int>(arg)) ? 1 : proc::kErrIo;
        case 0xd039:
            if (arg >= count) return proc::kErrBadArgument;
            if (!adapters[arg].state) return proc::kErrNotSupported;
            return neko_nv_adapter_reservation_status(adapters[arg].state);
        case 0xd03a:
            if (arg == 0) return neko_nv_sys_platform_check() ? 1 : proc::kErrIo;
            if (arg == 1) return neko_nv_sys_platform_report();
            return proc::kErrBadArgument;
        case 0xd03b:
            if (arg) return proc::kErrBadArgument;
            return neko_nv_phys_refs_check() ? 1 : proc::kErrIo;
        case 0xd03c: {
            if (arg) return proc::kErrBadArgument;
            int result = neko_nv_rng_check();
            return result < 0 ? proc::kErrIo : result;
        }
        case 0xd03d:
            if (arg) return proc::kErrBadArgument;
            return neko_nv_memory_stats_check() ? 1 : proc::kErrIo;
        case 0xd03e: {
            if (arg == 0) return neko_nv_acpi_namespace_check() ? 1 : proc::kErrIo;
            if (arg == 1) return neko_nv_acpi_namespace_report();
            if (arg == 2) {
                int result = neko_nv_acpi_static_config_check();
                return result < 0 ? proc::kErrIo : result;
            }
            return proc::kErrBadArgument;
        }
        case 0xd03f:
            if (arg) return proc::kErrBadArgument;
            return neko_nv_optional_platform_check() ? 1 : proc::kErrIo;
        case 0xd040:
            if (arg) return proc::kErrBadArgument;
            return static_cast<uint32_t>(published_stage);
        case 0xd041:
            if (arg) return proc::kErrBadArgument;
            return neko_nv_trace_check() ? 1 : proc::kErrIo;
        // Actual native private-user page test only. The native entry
        // points themselves enforce the exact integration boot flag, own
        // current process, bounded realized RAM and lease cleanup. These
        // are not NVIDIA import/registration or DMA interfaces.
        case 0xd042: return user_pin::diagnostic_begin_current(arg);
        case 0xd043: return user_pin::diagnostic_step(arg);
        case 0xd044: return capability_fixture(arg);
        case 0xd045:
            if (arg) return proc::kErrBadArgument;
            return neko_nv_cache_check() ? 1 : proc::kErrIo;
        case 0xd046: {
            if (arg == UINT64_MAX) return neko_nv_device_facts_check() ? 1 : proc::kErrIo;
            if (arg >= count) return proc::kErrBadArgument;
            if (!adapters[arg].state) return proc::kErrNotSupported;
            int result = neko_nv_device_facts_check_adapter(adapters[arg].state);
            return result < 0 ? proc::kErrIo : result;
        }
        // Private actual ordinary File and exact slot test, no FD grants.
        case 0xd047: return proc::fd_diagnostic_check(arg);
        case 0xd048: return proc::fd_diagnostic_step(arg);
        case 0xd049:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return neko_nv_temp_files_check() ? 1 : proc::kErrIo;
        case 0xd04a:
            if (arg) return proc::kErrBadArgument;
            // Fixed public DER metadata fixtures only; no certificate trust,
            // key operation, verified SPDM session, or backend readiness.
            return neko_nv_spdm_x509_check() ? 1 : proc::kErrIo;
        case 0xd04b:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return neko_nv_caps_handoff_status() ? 1 : proc::kErrIo;
        default: return proc::kErrNotSupported;
    }
}
