// Native transport for the portable RM code. No hardware DMA, display takeover or register writes.
#include "../module.hpp"
#include <neko/firmware_boot.hpp>
#include <neko/capability.hpp>
#include <neko/user_pin.hpp>
#include <neko/per_open_ram_fixture.hpp>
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
#include "user_pages_os.h"
#include "mcfg_os.h"
#include "desktop_services_os.h"
#include "pci_route_os.h"
#include "rm_file_private.h"
#include "rm_timer_os.h"
#include "tdisp_platform.h"
#include "gpu_lock_boot.h"
#include "rm_locks_boot.h"
#include "rmapi_lock_boot.h"
#include "rmapi_cache_os.h"
#include "server_boot.h"
#include "oplog_boot.h"
#include "sys_export_cache_boot.h"
#include "sys_child_boot.h"
#include "gpumgr_child_boot.h"
#include "fabric_child_boot.h"
#include "native_init_patch.h"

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

// Serialized, native probe-only owner state. These are successful acquisitions,
// not substitutes for the vendor's actual state or for full RM initialization.
struct ProbeResources {
    bool base, sink, thread_state, registry, vendor_log, hal, caps, temporary, control;
};
ProbeResources resources{};
bool base_fixture_passed;
// Only the actual native loader supplies an epoch. The module retains it
// through the whole synchronous prepublication acquisition/rollback, not
// as authority for any published operation.
uint64_t probe_load_epoch;

bool probe_load_owned() {
    const uint64_t epoch = drivers::current_load_epoch(&driver_load);
    // Other threads/IRQ or calls after the actual loader returned receive
    // zero from the kernel and never read our initializer's mutable state.
    return epoch && epoch == probe_load_epoch;
}

// Actual module-owned children of NVPort that must have retired before
// destroying the remaining root/sink/base in the private handoff. The
// observer does not acquire or release anything, and accepts no fake cold
// states based only on a wrapper's successful return.
bool native_base_children_cold() {
    return neko_nv_control_events_absent() && neko_nv_log_vendor_absent() &&
           neko_nv_tls_native_idle() && neko_nv_thread_native_idle() &&
           neko_nv_pages_idle() && neko_nv_user_pages_idle();
}

bool stop_prerequisites() {
    // Reverse ownership, before publication only. Never tear down the
    // parent of an owner that failed to release; don't hide an incomplete
    // unwind by continuing into the allocator's last-reference shutdown.
    if (!neko_nv_probe_prepublication_owner_context() || !neko_nv_empty_file_idle() ||
        !neko_nv_control_file_idle() || !neko_nv_timer_idle() || !neko_nv_adapter_boot_clean() ||
        !neko_nv_pages_idle() || !neko_nv_user_pages_idle()) return false;
    const bool verify_complete_parent_inverse = resources.vendor_log && resources.thread_state;
    if (resources.control) {
        if (!neko_nv_control_events_stop()) return false;
        resources.control = false;
    }
    if (resources.temporary) {
        if (!neko_nv_temp_files_stop()) return false;
        resources.temporary = false;
    }
    if (resources.caps) {
        if (!neko_nv_caps_stop()) return false;
        resources.caps = false;
    }
    if (resources.hal) {
        if (!neko_nv_hal_stop()) return false;
        resources.hal = false;
    }
    if (resources.vendor_log) {
        // Actual staged DB and NvLog each hold one TLS ref. The first TLS
        // owner has one Port ref, alongside base, NvLog and DBG. The log
        // stop itself checks every real buffer/callback/crash-record slot.
        if (!resources.thread_state || !neko_nv_thread_probe_entries_empty() ||
            !neko_nv_tls_probe_entries_empty(2) || neko_nv_port_native_refs() != 4)
            panic("nvidia: staged probe TLS/thread owners not empty before log retirement");
        if (!neko_nv_log_vendor_stop()) return false;
        if (!neko_nv_log_vendor_absent() || !neko_nv_thread_probe_entries_empty() ||
            !neko_nv_tls_probe_entries_empty(1) || neko_nv_port_native_refs() != 2)
            panic("nvidia: staged log retirement did not preserve its actual DB/TLS owner");
        resources.vendor_log = false;
    }
    if (resources.registry) {
        if (!neko_nv_registry_stop()) {
            if (!neko_nv_registry_boot_clean())
                panic("nvidia: live registry owner cannot be retired");
            return false;
        }
        resources.registry = false;
    }
    // A real unresolved registry owner prevents retirement of its module.
    if (!neko_nv_registry_boot_clean())
        panic("nvidia: global registry ownership unverified; refuse module retirement");
    if (resources.thread_state) {
        // The real staged stop checks empty owned arrays/maps and TLS1
        // before the last reference is released, including partial start.
        neko_nv_thread_state_stop();
        if (!neko_nv_probe_prepublication_owner_context() || !neko_nv_thread_native_idle() ||
            !neko_nv_tls_native_idle() || neko_nv_port_native_refs() != 1)
            panic("nvidia: staged thread/TLS retirement did not reach actual cold state");
        resources.thread_state = false;
    }
    if (resources.base && (neko_nv_port_native_refs() != 1 || !native_base_children_cold()))
        panic("nvidia: NVPort children or reference count not retired before base owner cleanup");
    if (resources.sink) {
        if (!neko_nv_log_sink_stop()) return false;
        resources.sink = false;
    }
    if (resources.base) {
        if (!neko_nv_port_base_stop()) return false;
        resources.base = false;
    }
    const bool cold = neko_nv_port_base_idle();
    if (cold && verify_complete_parent_inverse && sysinfo::integration_test_requested())
        term::write("[nvidia] actual probe-only empty NvLog, thread DB and TLS retirement verified (TLS refs 2 -> 1 -> 0); no OBJSYS\n");
    return cold;
}

bool start_prerequisites() {
    if (published_stage != PublishedStage::NotPublished ||
        !neko_nv_port_base_idle()) return false;
    resources.base = neko_nv_port_base_start();
    if (!resources.base) goto failed;
    resources.sink = neko_nv_log_sink_start();
    if (!resources.sink) goto failed;
    resources.thread_state = neko_nv_thread_state_start();
    if (!resources.thread_state) goto failed;
    term::write("[nvidia] upstream RM thread-state database and TLS allocated (full RM not initialized)\n");
    resources.registry = neko_nv_registry_start();
    if (!resources.registry) {
        if (!neko_nv_registry_boot_clean())
            panic("nvidia: global registry construction did not reach cold state");
        goto failed;
    }
    resources.vendor_log = neko_nv_log_vendor_start();
    if (!resources.vendor_log) goto failed;
    neko_nv_log_apply_registry();
    term::write("[nvidia] upstream RM registry, NVLog and debug initialized (full RM not initialized)\n");
    resources.hal = neko_nv_hal_start();
    if (!resources.hal) goto failed;
    term::write("[nvidia] upstream private NVOC GA106 HAL identification catalog allocated (no registered engine HAL)\n");
    resources.caps = neko_nv_caps_start();
    if (!resources.caps) {
        term::write("[nvidia] system capability metadata registration unavailable; RM startup remains blocked\n");
        goto failed;
    }
    term::write("[nvidia] upstream RM system read-only capability metadata registered; no capability FD or native credential grant\n");
    resources.temporary = neko_nv_temp_files_start();
    if (!resources.temporary) goto failed;
    // Independent actual control lock is created last, not as a side
    // effect of obtaining the base NVPort reference. A future full
    // loader would do this only after genuine vendor rm_init_rm success.
    resources.control = neko_nv_control_events_start();
    if (!resources.control) goto failed;
    term::write("[nvidia] NVPort and RM control event lock initialized\n");
    return true;
failed:
    if (!stop_prerequisites())
        term::write("[nvidia] native probe prerequisite rollback did not reach cold state\n");
    return false;
}

// Before any real control device is published, exercise independent native
// lifetimes on a real root-only capability tree. This is not an OBJSYS
// constructor, no extra thread-state DB, and no authority/grants.
bool check_base_resource_handoff() {
    if (!sysinfo::integration_test_requested() ||
        published_stage != PublishedStage::NotPublished || !neko_nv_port_base_idle())
        return false;
    bool base = neko_nv_port_base_start();
    if (!base) return false;
    bool sink = neko_nv_log_sink_start();
    bool root = sink && neko_nv_caps_root_start();
    bool control = false, vendor = false;
    bool ok = root && neko_nv_port_base_ref_check() &&
        neko_nv_caps_root_check() && neko_nv_log_sink_check() &&
        neko_nv_log_vendor_absent() && neko_nv_control_events_absent() &&
        !neko_nv_thread_state_check();
    if (ok) {
        // Incorrect release attempts are rejected while actual root/sink
        // exist, without consuming our base ref or touching their objects.
        ok = !neko_nv_port_base_start() && !neko_nv_port_base_stop() &&
             !neko_nv_log_sink_start() && !neko_nv_control_events_stop() &&
             neko_nv_port_base_check() && neko_nv_caps_root_check();
    }
    if (ok) {
        control = neko_nv_control_events_start();
        ok = control && neko_nv_control_events_check() &&
             !neko_nv_control_events_start() && !neko_nv_port_base_stop();
    }
    if (control) {
        if (!neko_nv_control_events_stop()) return false;
        control = false;
        ok &= !neko_nv_control_events_stop() && neko_nv_control_events_absent() &&
              neko_nv_port_base_check() && neko_nv_caps_root_check();
    }
    if (ok) {
        // Actual pinned TLS/DB allocation failures and cold retries on the
        // same root-only private thread, before any NvLog or control lock.
        ok = neko_nv_thread_init_failure_check() &&
             neko_nv_log_init_failure_check() &&
             neko_nv_port_base_check() && neko_nv_caps_root_check() &&
             neko_nv_log_vendor_absent() && neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual global GPU-lock registry constructor/destructor, private
        // root-only fixture. The two expected allocation failures must leave
        // tracked native ownership cold; no GPU lock or OBJSYS is acquired.
        ok = neko_nv_gpu_lock_boot_check();
        // The loader releases the module pages on a negative driver_load.
        // An objectively unclean owner/baseline cannot be retired that way.
        // Expected failures with proven cold ownership take normal rollback.
        if (!neko_nv_gpu_lock_boot_clean())
            panic("nvidia: global GPU-lock registry ownership unverified; refuse module retirement");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() && neko_nv_log_sink_check() &&
              neko_nv_log_vendor_absent() && neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual rmLocksAlloc/Free wrapper and its distinct receipt over
        // the genuine, empty GPU-lock registry. The pinned legacy macros
        // need no fake SYS and no GPU lock is acquired.
        ok = neko_nv_rm_locks_boot_check();
        if (!neko_nv_gpu_lock_boot_clean())
            panic("nvidia: RM locks wrapper/inner registry still owned after private fixture");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() && neko_nv_log_sink_check() &&
              neko_nv_log_vendor_absent() && neko_nv_control_events_absent();
    }
    if (ok) {
        // The actual mandatory global registry predecessor, at cold,
        // root-only prepublication state with no SYS-dependent work.
        ok = neko_nv_registry_boot_check();
        if (!neko_nv_registry_boot_clean())
            panic("nvidia: global registry fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual mandatory RM API lock allocation (not acquisition).
        // This fixture owns and retires its own cold registry and TLS.
        ok = neko_nv_rmapi_lock_boot_check();
        if (!neko_nv_rmapi_lock_boot_clean() || !neko_nv_registry_boot_clean())
            panic("nvidia: RM API lock fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual empty mandatory RMAPI cache. This private fixture owns and
        // retires its own real registry generation, not the probe's later
        // registry, and never initializes an RM control or client.
        ok = neko_nv_rmapi_cache_fixture();
        if (!neko_nv_rmapi_cache_boot_clean() || !neko_nv_registry_boot_clean())
            panic("nvidia: RMAPI cache fixture left unverified native owner");
        ok &= neko_nv_rmapi_cache_fixture_status() &&
              neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Genuine private empty resource-server storage and the original
        // policy-record constructor, no global server or client/catalogue.
        ok = neko_nv_server_boot_check();
        if (!neko_nv_server_boot_clean() || !neko_nv_registry_boot_clean())
            panic("nvidia: private resource-server fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Real original operational-event-log empty singleton lifecycle.
        // No entries, bindings, notification or event-buffer dispatch.
        ok = neko_nv_oplog_boot_check();
        if (!neko_nv_oplog_boot_clean())
            panic("nvidia: operational-event-log fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual typed cache storage from the one pinned system unit. No
        // export entries, client or OBJSYS object ever exists here.
        ok = neko_nv_sys_export_cache_boot_check();
        if (!neko_nv_sys_export_cache_boot_clean())
            panic("nvidia: private system export-cache fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Original child classes in sysChildObjects under a private real
        // Object, never a substitute global system. No discovery or heap.
        ok = neko_nv_sys_child_boot_check();
        if (!neko_nv_sys_child_boot_clean())
            panic("nvidia: private NVOC child fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual private empty GPU manager class under a real Object,
        // with unchanged vendor constructor/destructor/RTTI. No GPU or
        // architecture child, cache entry, grant or SYS is constructed.
        ok = neko_nv_gpumgr_child_boot_check();
        if (!neko_nv_gpumgr_child_boot_clean())
            panic("nvidia: private GPU manager child fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual private empty Fabric child storage, original sentinel
        // and destructor assertions, no events, peers or fabric operation.
        ok = neko_nv_fabric_child_boot_check();
        if (!neko_nv_fabric_child_boot_clean())
            panic("nvidia: private Fabric child fixture left unverified native owner");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() &&
              neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual private software-role registry/tickets and terminal
        // retirement, with no fabricated native adapter or hardware owner.
        ok = neko_nv_adapter_lifetime_check();
        if (!neko_nv_adapter_boot_clean())
            panic("nvidia: software adapter registry or firmware fixture left unverified ownership");
        ok &= neko_nv_port_base_check() && neko_nv_caps_root_check() &&
              neko_nv_log_sink_check() && neko_nv_log_vendor_absent() && neko_nv_control_events_absent();
    }
    if (ok) {
        // Actual NvLog/TLS reference and DBG lock, before any global
        // thread-state database. Check actual nested reference and lock
        // identity, and distinct native sink + root ownership.
        vendor = neko_nv_log_vendor_start();
        ok = vendor && neko_nv_log_vendor_ref_check() && neko_nv_log_check() &&
             !neko_nv_log_vendor_start() && !neko_nv_log_sink_stop() &&
             !neko_nv_thread_state_check() &&
             neko_nv_caps_root_check() && neko_nv_control_events_absent();
    }
    if (vendor) {
        if (!neko_nv_log_vendor_stop()) return false;
        vendor = false;
        ok &= !neko_nv_log_vendor_stop() && neko_nv_log_vendor_absent() &&
              neko_nv_log_sink_check() && neko_nv_caps_root_check() &&
              neko_nv_port_base_check();
    }
    if (ok) {
        vendor = neko_nv_log_vendor_start();
        ok = vendor && neko_nv_log_vendor_ref_check() && neko_nv_log_check() &&
             !neko_nv_thread_state_check() && neko_nv_caps_root_check();
    }
    // Roll back the unpublished root-only profile to actual cold state.
    if (!neko_nv_gpu_lock_boot_clean())
        panic("nvidia: global GPU-lock registry owner still live before base rollback");
    if (!neko_nv_registry_boot_clean())
        panic("nvidia: global registry owner still live before base rollback");
    if (!neko_nv_rmapi_lock_boot_clean())
        panic("nvidia: RM API lock owner still live before base rollback");
    if (!neko_nv_rmapi_cache_boot_clean())
        panic("nvidia: RMAPI cache owner still live before base rollback");
    if (!neko_nv_server_boot_clean())
        panic("nvidia: private resource-server storage still live before base rollback");
    if (!neko_nv_oplog_boot_clean())
        panic("nvidia: operational-event-log still live before base rollback");
    if (!neko_nv_sys_export_cache_boot_clean())
        panic("nvidia: private system export-cache still live before base rollback");
    if (!neko_nv_sys_child_boot_clean())
        panic("nvidia: private NVOC child tree still live before base rollback");
    if (!neko_nv_gpumgr_child_boot_clean())
        panic("nvidia: private GPU manager child tree still live before base rollback");
    if (!neko_nv_fabric_child_boot_clean())
        panic("nvidia: private Fabric child tree still live before base rollback");
    if (vendor && !neko_nv_log_vendor_stop()) return false;
    // This private owner has exactly one base reference left. A status
    // mismatch may be an ordinary fixture failure, but a real unresolved
    // child/ref is not permission to retire its parents or module image.
    if (neko_nv_port_native_refs() != 1 || !native_base_children_cold())
        panic("nvidia: private handoff NVPort children or reference count did not retire");
    if (root && !neko_nv_caps_root_stop()) return false;
    if (sink && !neko_nv_log_sink_stop()) return false;
    if (!neko_nv_port_base_stop()) return false;
    return ok && neko_nv_port_base_idle() &&
           neko_nv_control_events_absent() && neko_nv_log_vendor_absent() &&
           !neko_nv_log_resources_live();
}

bool check_prerequisites() {
    if (!neko_nv_port_base_check() || !neko_nv_control_events_check() ||
        !neko_nv_thread_state_check() || !neko_nv_registry_check() || !neko_nv_log_check() || !neko_nv_hal_check() ||
        !neko_nv_nvlink_check() || !neko_nv_process_kernel_check() || !neko_nv_caps_check() ||
        !neko_nv_temp_files_restart_check() || !neko_nv_temp_files_check() ||
        !neko_nv_caps_handoff_check() || !neko_nv_empty_file_fixture())
        return false;
    if (!neko_nv_timer_fixture()) return false;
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
// The immutable boot probe list is not itself a lifetime reference. Verify
// each actual nonnull state by an exact held registry receipt, including the
// enumerated PCI index, and seal against the actual number of Live records.
bool seal_probe_adapters() {
    uint32_t live = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& a = adapters[i];
        if (!a.state) continue;
        NekoNvAdapterRef lease{};
        NekoNvAdapterView view{};
        if (!neko_nv_adapter_hold_state(a.state, &lease)) return false;
        const bool exact = neko_nv_adapter_ref_view(&lease, &view) &&
            view.owner == a.state && view.native && view.pending && view.index == a.index;
        if (!neko_nv_adapter_ref_release(&lease)) neko_nv_adapter_lifetime_fault();
        if (!exact) return false;
        // Each PCI index was enumerated exactly once by the boot loop.
        ++live;
    }
    return neko_nv_adapter_seal(live);
}

int64_t fail_unpublished_probe(int64_t status) {
    // Terminal close must retire all actual pending/adapter/snapshot owners
    // before any parent is released. Do not throw away a retained pointer
    // on failed cleanup; the loader would otherwise unmap our module.
    if (!neko_nv_adapter_unpublished_retire_all() || !neko_nv_adapter_boot_clean())
        neko_nv_adapter_lifetime_fault();
    for (uint32_t i = 0; i < count; ++i) adapters[i].state = nullptr;
    if (!stop_prerequisites())
        term::write("[nvidia] unpublished probe resource teardown incomplete\n");
    return status;
}
} // namespace

extern "C" uint64_t neko_nv_control_published_epoch() {
    const uint64_t committed = drivers::published_load_epoch(&driver_load);
    // False before kernel commit: do not inspect mutable module load state.
    // After the commit lock's release/acquire, this stage is immutable.
    return committed && published_stage == PublishedStage::ProbeControlOnly ? committed : 0;
}

extern "C" int neko_nv_probe_prepublication_owner_context() {
    // Check the real authenticated current initializer first. This is not
    // a published closing phase or the future full-SYS owner receipt.
    return probe_load_owned() && published_stage == PublishedStage::NotPublished &&
           !proc::current() && !neko_nv_in_irq() && neko_nv_can_sleep();
}

extern "C" int neko_nv_adapter_boot_owner_context() {
    // Actual current prepublication boot owner; not an integration-only
    // fake device or a published/hotplug/unload entry.
    return probe_load_owned() && published_stage == PublishedStage::NotPublished &&
           !proc::current() && !neko_nv_in_irq();
}

extern "C" int neko_nv_init_fixture_allowed() {
    // Real private root-only integration phase, never published control,
    // no process or IRQ using another thread's fixture.
    return probe_load_owned() && sysinfo::integration_test_requested() &&
           published_stage == PublishedStage::NotPublished &&
           !proc::current() && !neko_nv_in_irq() &&
           !resources.thread_state && !resources.vendor_log &&
           neko_nv_port_base_check() && neko_nv_caps_root_check() &&
           neko_nv_log_vendor_absent() && neko_nv_control_events_absent();
}

static int64_t load_unpublished_probe() {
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
    // Only the private native report in this probe. A future full loader
    // must independently start and check the *raw* TDISP gate before any
    // vendor Boolean consumer. A legitimate blocked report is not a load
    // error for the existing probe-only path and never allows protected map.
    if (!neko_nv_tdisp_fixture_start()) return proc::kErrIo;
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
    // Actual isolated owner handoff test must finish cold before a real
    // probe-profile bootstrap. No full RM is executed in either profile.
    if (sysinfo::integration_test_requested()) {
        base_fixture_passed = check_base_resource_handoff();
        if (!base_fixture_passed) return proc::kErrIo;
    }
    if (!start_prerequisites()) return proc::kErrIo;
    // Test pinned upstream lifecycles before publication only, including
    // the actual NVPort base reaching cold state and a new acquisition.
    if (sysinfo::integration_test_requested()) {
        bool checked = vfs::owned_namespace_check() && check_prerequisites();
        bool stopped = stop_prerequisites();
        if (!checked || !stopped || !neko_nv_port_base_idle() || !start_prerequisites())
            return proc::kErrIo;
        if (!check_prerequisites()) {
            (void)stop_prerequisites();
            return proc::kErrIo;
        }
        term::write("[nvidia] actual independent NVPort, control event, native sink and vendor NvLog/DBG owners drained and restarted; no OBJSYS\n");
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
    if (!seal_probe_adapters()) return fail_unpublished_probe(proc::kErrIo);
    // Preflight the two files independently of device presence. This also runs
    // in QEMU. The RM must revalidate each newly opened snapshot on real use.
    verified_firmware = neko_nv_verify_ga10x();
    if ((verified_firmware & ~3u) || !neko_nv_firmware_snapshot_idle())
        return fail_unpublished_probe(proc::kErrIo);
    // Clients can negotiate the ABI even when no GPU is installed.
    auto result = neko_nv_create_control_device(probe_load_epoch);
    if (result < 0) return fail_unpublished_probe(result);
    if (result == 0) published_stage = PublishedStage::ProbeControlOnly;
    return result;
}

int64_t driver_load() {
    const uint64_t epoch = drivers::current_load_epoch(&driver_load);
    if (!epoch) return proc::kErrAccess;
    if (probe_load_epoch) panic("nvidia: unexpected existing load owner");
    probe_load_epoch = epoch;
    const int64_t status = load_unpublished_probe();
    // The kernel loader releases the module image immediately on a negative
    // load result. Earlier failures may have stopped the reverse cleanup
    // chain before reaching a still-live registry or GPU-lock registry.
    // Check their actual ownership at the single retirement boundary,
    // including paths that returned early from stop_prerequisites(). An
    // ordinary clean failure still returns its original error. This is not
    // a published unload path, and does not claim missing teardown succeeded.
    if (status < 0) {
        if (!neko_nv_adapter_boot_clean())
            neko_nv_adapter_lifetime_fault();
        if (!neko_nv_registry_boot_clean())
            panic("nvidia: global registry still owned at failed module load");
        if (!neko_nv_gpu_lock_boot_clean())
            panic("nvidia: global GPU-lock registry still owned at failed module load");
        if (!neko_nv_rmapi_lock_boot_clean())
            panic("nvidia: RM API lock still owned at failed module load");
        if (!neko_nv_rmapi_cache_boot_clean())
            panic("nvidia: RMAPI cache still owned at failed module load");
        if (!neko_nv_server_boot_clean())
            panic("nvidia: private resource-server storage still owned at failed module load");
        if (!neko_nv_oplog_boot_clean())
            panic("nvidia: operational-event-log still owned at failed module load");
        if (!neko_nv_sys_export_cache_boot_clean())
            panic("nvidia: private system export-cache still owned at failed module load");
        if (!neko_nv_sys_child_boot_clean())
            panic("nvidia: private NVOC child tree still owned at failed module load");
        if (!neko_nv_gpumgr_child_boot_clean())
            panic("nvidia: private GPU manager child tree still owned at failed module load");
        if (!neko_nv_fabric_child_boot_clean())
            panic("nvidia: private Fabric child tree still owned at failed module load");
        if (!neko_nv_empty_file_idle() || !neko_nv_control_file_idle())
            panic("nvidia: actual native File ownership still live at failed module load");
        if (!neko_nv_pages_idle() || !neko_nv_user_pages_idle())
            panic("nvidia: actual native CPU memory ownership still live at failed module load");
        // The base's true zero-ref/child-owner predicate also covers early
        // failures (including unsuccessful vendor or TLS stop) that could
        // otherwise return with actual module-owned state still live.
        if (!neko_nv_port_base_idle())
            panic("nvidia: NVPort/native child ownership still live at failed module load");
    } else {
        if (status || published_stage != PublishedStage::ProbeControlOnly)
            panic("nvidia: unverified successful control load");
        if (sysinfo::integration_test_requested()) {
            if (!neko_nv_control_precommit_check(epoch))
                panic("nvidia: active load unexpectedly admitted a named File");
            term::write("\n[nvidia] actual active load epoch denied named control open; zero native File owners verified\n");
        }
    }
    if (!probe_load_owned()) panic("nvidia: native initialization owner lost");
    probe_load_epoch = 0;
    return status;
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
        case 0xd04c:
            if (arg) return proc::kErrBadArgument;
            // Fixed public mathematical signature vectors only. This does
            // not verify trust chains, sign or authorize an SPDM session.
            return neko_nv_spdm_public_verify_check() ? 1 : proc::kErrIo;
        case 0xd04d:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Read-only actual live state + completed prepublication
            // ownership fixture; never destroys published global objects.
            return base_fixture_passed && neko_nv_port_base_check() &&
                   neko_nv_control_events_check() && neko_nv_log_vendor_state_check() &&
                   neko_nv_caps_handoff_status() ? 1 : proc::kErrIo;
        case 0xd04e:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return neko_nv_thread_init_failure_status() ? 1 : proc::kErrIo;
        case 0xd04f: {
            if (arg) return proc::kErrBadArgument;
            // Standard ephemeral P384 with the actual native entropy
            // policy: 1 denied and checked, 2 real pair; never SPDM-ready.
            const int result = neko_nv_spdm_ecdh_check();
            return (result == 1 || result == 2) ? result : proc::kErrIo;
        }
        case 0xd050:
            // Harmless ordinary /dev/null reservations, no authority.
            // Native entry enforces the integration-only and owner/image gates.
            return proc::fd_reservation_diagnostic(arg);
        case 0xd051:
            // Signed, synchronous CPU-only private current-process pin test
            // on the integration profile with no enumerated supported GPU.
            // No vendor RM registration, token output, or DMA.
            if (!sysinfo::integration_test_requested() || count) return proc::kErrNotSupported;
            return neko_nv_user_pages_check(arg);
        case 0xd052:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return neko_nv_control_publication_check();
        case 0xd053:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Completed private NvLog/DBG fault/retry fixture and actual
            // live ownership. No failure injection after publication.
            return neko_nv_log_init_failure_status() ? 1 : proc::kErrIo;
        case 0xd054: {
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Actual trusted MCFG copy or explicit unavailable. Never
            // disclose firmware bytes, ECAM addresses or map config space.
            const int result = neko_nv_mcfg_check();
            return result < 0 ? proc::kErrIo : result;
        }
        case 0xd055: {
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Actual below-4GiB private CPU RAM and native high-RAM
            // inventory result; no GPU/domain/DMA addresses are granted.
            const int result = neko_nv_dma32_check();
            return (result == 1 || result == 2) ? result : proc::kErrIo;
        }
        case 0xd056:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Truthful absence of specific native services, not hardware
            // absence, an I2C transfer, or successful power management.
            return neko_nv_acpi_namespace_check() && neko_nv_desktop_services_check()
                ? 1 : proc::kErrIo;
        case 0xd057: {
            if (arg > 1) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Scalar evidence only, never a caller-supplied BDF, raw config
            // address, chipset activation, or additional hardware permission.
            const int r = neko_nv_pci_route_check(arg);
            return r < 0 ? proc::kErrIo : r;
        }
        case 0xd058:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Completed prepublication anonymous empty owner only. No live
            // RM file-private pointer, File creation, or admitted RM client.
            return neko_nv_empty_file_fixture_status() ? 1 : proc::kErrIo;
        case 0xd059:
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Only completed private ordinary-clock producer/drain proof;
            // no active timer, RM callback, interrupt or device admission.
            return neko_nv_timer_fixture_status() ? 1 : proc::kErrIo;
        case 0xd05a: {
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            // Independently measured native ordinary/no-service or blocked
            // platform report. No TDI state, protected mapping or admission.
            const int r = neko_nv_tdisp_fixture_check();
            return (r == 1 || r == 2) ? r : proc::kErrIo;
        }
        case 0xd05b:
            // Only four fresh ordinary own CPU-RAM fixture descriptors.
            // No caller source, address, raw mapping backend or RM grant.
            if (arg) return proc::kErrBadArgument;
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return proc::per_open_ram_fixture(arg);
        case 0xd05c:
            // Historical relation to the actual held readable control File,
            // never an opener ID, credential, permission or operation lease.
            if (!sysinfo::integration_test_requested()) return proc::kErrNotSupported;
            return neko_nv_ctl_principal_check(static_cast<int64_t>(arg));
        default: return proc::kErrNotSupported;
    }
}
