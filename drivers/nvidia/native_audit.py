#!/usr/bin/env python3
"""Inventory a non-shippable native RM startup closure against real module ABI.

Counts are symbol-level link prerequisites, not proof of calling semantics,
initialization order, hardware support, firmware authentication or isolation.
Never feed this diagnostic artifact into the signed driver build.
"""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import subprocess

ROOTS = ("rm_init_rm", "rm_shutdown_rm")
DRIVER_ROOTS = ("driver_load", "driver_unload", "driver_ioctl")
# Identical TDISP source is compiled in two deliberately disjoint namespaces.
# The raw ABI has an unpublished guard until a future measured full-loader
# admission. The signed diagnostic never exports the vendor data or callbacks.
TDISP_RAW_DEFS = {"os_tdisp_enabled": "D",
                   "os_is_tdisp_tdi_run_state": "T", "os_map_device_paddr_range_protected": "T",
                   "neko_nv_tdisp_platform_start": "T", "neko_nv_tdisp_platform_ready": "T",
                   "neko_nv_tdisp_platform_check": "T"}
TDISP_PRIVATE_DEFS = {"neko_nv_fixture_tdisp_enabled": "D",
                       "neko_nv_fixture_tdisp_tdi_run_state": "T", "neko_nv_fixture_map_protected": "T",
                       "neko_nv_tdisp_fixture_start": "T", "neko_nv_tdisp_fixture_ready": "T",
                       "neko_nv_tdisp_fixture_check": "T"}


def tdisp_alias_contract(raw_defs, private_defs):
    return raw_defs == TDISP_RAW_DEFS and private_defs == TDISP_PRIVATE_DEFS and not set(raw_defs) & set(private_defs)

# Actual pinned Linux-to-portable-RM interface calls for a PCI dGPU. These
# are additional diagnostic roots only, not a runtime sequence to execute.
# Do not pull them into the signed pre-OBJSYS probe or replace vendor code.
DEVICE_ROOT_GROUPS = {
    "pci-probe-private-state": (
        "rm_wait_for_bar_firewall", "rm_is_supported_pci_device", "rm_init_event_locks",
        "rm_is_supported_device", "rm_init_private_state", "rm_free_private_state",
        "rm_destroy_event_locks", "rm_set_rm_firmware_requested", "rm_get_gpu_uuid_raw"),
    "platform-power-and-remove": (
        "rm_init_dynamic_power_management", "rm_enable_dynamic_power_management",
        "rm_cleanup_dynamic_power_management", "rm_ref_dynamic_power", "rm_unref_dynamic_power",
        "rm_check_for_gpu_surprise_removal", "rm_i2c_remove_adapters"),
    "adapter-init-and-stop": (
        "rm_read_registry_dword", "rm_is_msix_allowed", "rm_init_adapter",
        "rm_request_dnotifier_state", "rm_disable_adapter", "rm_shutdown_adapter"),
    "irq-and-timer-delivery": (
        "rm_gpu_handle_mmu_faults", "rm_isr", "rm_isr_bh", "rm_isr_bh_unlocked",
        "rm_run_rc_callback", "rm_run_nano_timer_callback"),
    "client-ioctl-and-release": ("rm_validate_ioctls", "rm_ioctl", "rm_cleanup_file_private"),
}
DEVICE_ROOTS = tuple(name for roots in DEVICE_ROOT_GROUPS.values() for name in roots)

# Source-level call-order observations, not a substitute for a functioning
# owner or runtime proof. In particular, a resolved OS mapping symbol can
# correctly refuse access because no authorized adapter/domain exists.
DEVICE_PREREQUISITES = (
    {"phase": "global initialization before device entry",
     "pinned_source": "kernel-open/nvidia/nv.c: global rm_init_rm; src/kernel/core/system.c: sysConstruct_IMPL",
     "requires": "actual full OBJSYS/GPU manager/resource server/thread state/API and GPU locks; configure trusted platform and authorization",
     "not_proven": "private HAL catalog, capability metadata and probe-only global prerequisites are not full RM"},
    {"phase": "PCI probe before private state",
     "pinned_source": "kernel-open/nvidia/nv-pci.c: nv_pci_probe; nv.c: nv_lock_init_locks",
     "requires": "real supported PCI function and resource authority; Linux checks firmware firewall and identity, enables/validates device resources, reserves BAR0, initializes OS device state and RM event locks before rm_init_private_state",
     "not_proven": "PCI enumeration, read-only BOOT42, software-only preattach reservation or borrowed BAR descriptor do not establish writable BAR/DMA/IRQ ownership"},
    {"phase": "first device-private constructor",
     "pinned_source": "arch/nvalloc/unix/src/osapi.c: rm_init_private_state -> osinit.c: RmInitPrivateState",
     "requires": "actual native os_map_kernel_space/unmap contract for the owned register aperture; private nv_priv_t allocation, real gpumgrRegisterGpuId, GpuArch/DMA-width negotiation and actual private owner state",
     "not_proven": "non-invasive BOOT42 mapping and reported DMA width alone do not make this constructor safe or successful; no fake GPU manager or private pointer"},
    {"phase": "firmware and engine initialization",
     "pinned_source": "nv-pci.c: firmware request and nv_start_device; nv.c: device workers/IRQ setup; osapi.c: rm_init_adapter; osinit.c: RmInitAdapter",
     "requires": "real per-device owner and IRQ/worker routes, thread-state/API lock, authorized register maps and actual DMA domain, pinned verified firmware policy and GSP initialization, real OBJGPU/engine HAL then environment checks and RM API/GPU registration",
     "not_proven": "verified firmware bytes/host staging are not GSP execution; no fake DMA success, device state publication, or relaxed signature"},
    {"phase": "IRQ, timer and user client runtime",
     "pinned_source": "kernel-open/nvidia/nv.c: nvidia_isr and both bottom halves, RC timer, nv_validate_ioctl_data/nvidia_ioctl; nv-nano-timer.c; unix_intr.c and osapi.c",
     "requires": "real initialized nv_priv_t and OBJGPU, correct IRQ lifetime and locked/unlocked deferred paths; actual timer context; real per-file nv_file_private_t and input validation, resource-server/client authorization, event and user mapping lifecycle",
     "not_proven": "native PCI IRQ inventory, version-only control fd or harmless kernel File/ref fixture is not operational RM IRQ, timer or user API"},
    {"phase": "ordered stop and cleanup",
     "pinned_source": "kernel-open/nvidia/nv.c: nv_shutdown_adapter; nv-pci.c: nv_pci_remove and failure labels; osapi.c: rm_disable_adapter/rm_shutdown_adapter",
     "requires": "disable via real RM locks, flush deferred work, quiesce/remove IRQ and bottom-half workers before shutdown, unwind real resources, private GPU owner and event locks, clean file-private clients before freeing their owning state",
     "not_proven": "a successful relocatable audit or probe-only unload refusal is not teardown of active GPU resources"},
)

NVLINK_HOST = {
    "nvlink_acquireLock", "nvlink_assert", "nvlink_free", "nvlink_malloc",
    "nvlink_memcpy", "nvlink_memset", "nvlink_releaseLock", "nvlink_sleep",
    "nvlink_allocLock", "nvlink_freeLock", "nvlink_isLockOwner", "nvlink_print",
}
RUNTIME = {"memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
           "strncpy", "strnlen", "_GLOBAL_OFFSET_TABLE_"}
WEAK_OR_COMMON = set("WwVvCc")


def classify(name):
    if name.startswith(("__x86_indirect_thunk_", "__x86_return_thunk",
                        "__stack_chk_", "__udiv", "__div", "__umod", "__mod",
                        "__mul", "__fix", "__float", "__atomic_", "__sync_")):
        return "compiler-runtime"
    if name in RUNTIME or name.startswith("_ZN4neko"):
        return "kernel-runtime"
    if (name.startswith(("os_", "nv_", "neko_nv_")) or name in NVLINK_HOST
            or name in {"nvidia_caps_root", "nv_parms", "cur_debuglevel"}):
        return "os-adapter-abi"
    if name.startswith(("libspdm_", "mbedtls_", "libos", "spdm_")):
        return "external-vendor-library"
    if name.startswith(("__nvoc_", "Rm", "rmapi", "rmLocks", "gpumgr")):
        return "vendor-internal"
    return "unclassified"


def nm(path, undefined=False):
    args = ["llvm-nm", "-P", "-g", "--undefined-only" if undefined else "--defined-only", str(path)]
    lines = subprocess.run(args, check=True, text=True, stdout=subprocess.PIPE).stdout.splitlines()
    result = {}
    for line in lines:
        fields = line.split()
        if len(fields) < 2:
            raise ValueError(f"unrecognized llvm-nm line for {path}: {line!r}")
        name, kind = fields[:2]
        if len(kind) != 1:
            raise ValueError(f"unrecognized symbol type for {path}: {line!r}")
        result[name] = kind
    return result


def describe(vendor_defined, imports, providers, prelink_defined, final_defined, kernel_exports, raw_providers=None):
    by_name = defaultdict(list)
    for provider, symbols in providers.items():
        for name, kind in symbols.items():
            # Only real definitions retained in *both* native links count.
            if name in prelink_defined and name in final_defined:
                by_name[name].append({"object": provider, "type": kind})
    module_matches = {n: by_name[n] for n in sorted(imports) if n in by_name}
    kernel_matches = sorted(set(imports) & kernel_exports - set(module_matches))
    missing = sorted(set(imports) - set(module_matches) - set(kernel_matches))
    raw_by_name = defaultdict(list)
    for provider, symbols in {**providers, **(raw_providers or {})}.items():
        for name, kind in symbols.items():
            raw_by_name[name].append({"object": provider, "type": kind})
    unretained = {n: raw_by_name[n] for n in missing if n in raw_by_name}
    absent = [n for n in missing if n not in unretained]
    overlaps = []
    for name in sorted(set(vendor_defined) & set(by_name)):
        kind = vendor_defined[name]
        defs = by_name[name]
        strong = kind not in WEAK_OR_COMMON and any(x["type"] not in WEAK_OR_COMMON for x in defs)
        # Equal symbol names or sizes alone do not establish equivalent
        # providers. Never suppress a strong duplicate or replace an upstream
        # vendor definition. Let the real linker test collisions.
        overlaps.append({"symbol": name, "vendor_type": kind, "module": defs,
                         "link_risk": "strong-duplicate-candidate" if strong else "weak-or-common-overlap"})
    return {
        "vendor_import_count": len(imports),
        "vendor_defined_count": len(vendor_defined),
        "resolved_by_native_module": module_matches,
        "resolved_by_kernel_export_table": kernel_matches,
        "unimplemented_or_unretained": [
            {"symbol": n, "class": classify(n),
             "disposition": "present-before-gc-not-retained-export" if n in unretained else "no-native-provider-found"}
            for n in missing],
        "present_before_gc_not_retained_export": unretained,
        "no_native_provider_found": [{"symbol": n, "class": classify(n)} for n in absent],
        "missing_counts_by_class": dict(sorted(Counter(classify(n) for n in missing).items())),
        "unimplemented_counts_by_class": dict(sorted(Counter(classify(n) for n in absent).items())),
        "vendor_module_definition_overlaps": overlaps,
        "external_linux_thunks": sorted(n for n in imports if n.startswith(("__x86_indirect_thunk_", "__x86_return_thunk"))),
    }


def unique_exact_inputs(paths):
    # Coalesce duplicate inputs only when byte-for-byte the exact compiled
    # object. Identical symbol names aren't evidence of an identical object.
    known = {}
    unique, aliases = [], []
    for path in paths:
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest in known and known[digest].read_bytes() == path.read_bytes():
            aliases.append({"same_object": known[digest].name, "duplicate_input": path.name,
                            "sha256": digest})
        else:
            known[digest] = path
            unique.append(path)
    return unique, aliases


def link_attempt(ld, out, objects, label, extra_roots=()):
    image = out / (label + ".audit.o")
    image.unlink(missing_ok=True)
    args = [ld, "-r", "--gc-sections"]
    if "lld" in Path(ld).name:
        args.append("--error-limit=0")
    roots = tuple(dict.fromkeys(ROOTS + DRIVER_ROOTS + tuple(extra_roots)))
    for name in roots:
        args += ["-u", name]
    args += ["-o", str(image)] + [str(p) for p in objects]
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log = label + "-link.log"
    (out / log).write_text(result.stdout)
    summary = {"returncode": result.returncode, "diagnostics": log, "roots": list(roots)}
    if result.returncode:
        image.unlink(missing_ok=True)
        summary["status"] = "link-blocked"
    else:
        subprocess.run(["llvm-objcopy", "--strip-unneeded", str(image)], check=True)
        remaining = nm(image, undefined=True)
        if extra_roots and not set(extra_roots) <= set(nm(image)):
            raise RuntimeError("requested runtime-only roots absent from actual diagnostic closure")
        summary.update(status="relocatable-only-not-a-driver",
                       artifact=image.name,
                       unresolved=[{"symbol": n, "class": classify(n)} for n in sorted(remaining)])
    return summary


# These are explicit alternative *translation-unit* providers, not a list
# of symbols to suppress. If the adapter actually includes the pinned
# upstream C source, compiling its standalone unit a second time is wrong.
# Verify that exact inclusion in the adapter source before selecting it.
SOURCE_REPLACEMENTS = {
    "osapi.o": ("bridge.c", "arch/nvalloc/unix/src/osapi.c", "bridge.o"),
    "kernel_gsp.o": ("gsp.c", "src/kernel/gpu/gsp/kernel_gsp.c", "gsp.o"),
    "nvlog_printf.o": ("log_boot.c", "src/kernel/diagnostics/nvlog_printf.c", "log_boot.o"),
}


COMPILED_REPLACEMENTS = {
    "osapi.o": ("osapi-native.o", "osapi.c", ("RmPerformVersionCheck",)),
    "kernel_gsp.o": ("kernel-gsp-native.o", "kernel_gsp.c",
                     ("_kgspFwContainerGetSection", "_kgspFwContainerVerifyVersion")),
    "nvlog_printf.o": ("nvlog-printf-native.o", "nvlog_printf.c",
                       ("neko_nv_vendor_dbg_printf", "neko_nv_vendor_dbg_vprintf", "nvDbgInit", "nvDbgDestroy")),
    "nvlog.o": ("nvlog-native.o", "nvlog.c",
                ("nvlogInit", "nvlogDestroy", "neko_nv_nvlog_native_ready", "neko_nv_nvlog_native_idle")),
    "core.o": ("port-core-native.o", "core.c",
               ("portInitialize", "portShutdown", "portIsInitialized", "neko_nv_port_native_refs")),
    "tls.o": ("tls-native.o", "tls.c",
              ("tlsInitialize", "tlsShutdown", "neko_nv_tls_native_refs", "neko_nv_tls_native_idle",
               "neko_nv_tls_native_entries_empty")),
    "thread_state.o": ("thread-state-native.o", "thread_state.c",
                       ("threadStateGlobalAlloc", "threadStateGlobalFree", "neko_nv_thread_native_idle",
                        "neko_nv_thread_native_drain_ready")),
    "os_stubs.o": ("os-stubs-native.o", "os_stubs.c",
                   ("osInitGetAcpiTable", "osGetAcpiTable")),
    "g_fabric_nvoc.o": ("g-fabric-native.o", "g_fabric_nvoc.c",
                        ("__nvoc_objCreate_Fabric", "__nvoc_objCreateDynamic_Fabric", "__nvoc_ctor_Fabric", "__nvoc_dtor_Fabric")),
    "fabric.o": ("fabric-native.o", "fabric.c",
                 ("fabricConstruct_IMPL", "fabricDestruct_IMPL", "fabricImportCacheInsert_IMPL", "fabricPostEventsV2_IMPL",
                  "neko_nv_fabric_child_storage_is")),
    "g_gpu_mgr_nvoc.o": ("g-gpumgr-native.o", "g_gpu_mgr_nvoc.c",
                         ("__nvoc_objCreate_OBJGPUMGR", "__nvoc_objCreateDynamic_OBJGPUMGR",
                          "__nvoc_ctor_OBJGPUMGR", "__nvoc_dtor_OBJGPUMGR")),
    "g_platform_nvoc.o": ("g-platform-native.o", "g_platform_nvoc.c",
                          ("__nvoc_objCreate_OBJPFM", "__nvoc_objCreateDynamic_OBJPFM",
                           "__nvoc_ctor_OBJPFM", "__nvoc_dtor_OBJPFM")),
    "g_carveout_mgr_nvoc.o": ("g-carveout-native.o", "g_carveout_mgr_nvoc.c",
                             ("__nvoc_objCreate_CarveoutMgr", "__nvoc_objCreateDynamic_CarveoutMgr",
                              "__nvoc_ctor_CarveoutMgr", "__nvoc_dtor_CarveoutMgr")),
    "carveout_mgr.o": ("carveout-native.o", "carveout_mgr.c",
                       ("carveoutmgrConstruct_IMPL", "carveoutmgrDestruct_IMPL", "carveoutmgrAcquireHeap_IMPL",
                        "carveoutmgrReleaseHeap_IMPL", "carveoutmgrAllocHeapBlock_IMPL")),
    "system.o": ("system-export-native.o", "system.c",
                 ("coreInitializeRm", "coreShutdownRm", "RmInitRm", "RmDestroyRm",
                  "sysConstruct_IMPL", "sysDestruct_IMPL", "neko_nv_sys_export_cache_fixture_init",
                  "neko_nv_sys_export_cache_fixture_cold", "neko_nv_sys_export_cache_fixture_free")),
    "op_event_log.o": ("oplog-native.o", "op_event_log.c",
                       ("opEventLogConstruct", "opEventLogDestruct", "opEventLogAppend",
                        "opevtlogRegisterBind", "neko_nv_oplog_native_idle",
                        "neko_nv_oplog_native_empty", "neko_nv_oplog_native_object_size")),
    "rs_server.o": ("rs-server-native.o", "rs_server.c",
                    ("serverConstruct", "serverDestruct", "serverAllocClient", "serverFreeResourceTree",
                     "neko_nv_server_storage_cold", "neko_nv_server_storage_empty",
                     "neko_nv_server_fixture_destroy")),
    "sharing.o": ("sharing-native.o", "sharing.c",
                 ("serverInitGlobalSharePolicies", "serverShareResourceLookupLockFlags")),
    "osinit.o": ("osinit-registry-native.o", "osinit.c",
                 ("osRmInitRm", "RmShutdownRm", "osAttachGpu")),
    "rmapi.o": ("rmapi-lock-native.o", "rmapi.c",
                ("rmapiInitialize", "rmapiShutdown", "rmapiLockIsOwner",
                 "neko_nv_rmapi_lock_native_idle", "neko_nv_rmapi_lock_fixture_init",
                 "neko_nv_rmapi_lock_fixture_free", "neko_nv_rmapi_lock_fixture_cold",
                 "neko_nv_rmapi_lock_fixture_probe", "neko_nv_rmapi_empty_owned",
                 "neko_nv_rmapi_shutdown_empty_owned")),
    "rmapi_cache.o": ("rmapi-cache-native.o", "rmapi-cache-native.c",
                    ("rmapiControlCacheInit", "rmapiControlCacheFree", "rmapiControlCacheGetMode",
                     "neko_nv_rmapi_cache_native_idle", "neko_nv_rmapi_cache_native_empty_owned",
                     "neko_nv_rmapi_cache_native_lock_check")),
    "registry.o": ("registry-native.o", "registry.c",
                   ("RmInitRegistry", "RmDestroyRegistry", "neko_nv_registry_native_idle",
                    "neko_nv_registry_native_generation")),
    "locks_common.o": ("rm-locks-native.o", "locks_common.c",
                       ("rmLocksAlloc", "rmLocksFree", "rmLocksAcquireAll", "rmLocksReleaseAll",
                        "workItemLocksAcquire", "workItemLocksRelease", "neko_nv_rm_locks_native_owned")),
    "locks.o": ("gpu-lock-native.o", "locks.c",
                ("rmGpuLockInfoInit", "rmGpuLockInfoDestroy", "neko_nv_gpu_lock_native_idle",
                 "neko_nv_gpu_lock_native_empty_ready")),
}

# Exact verified input and generated source provenance for the native
# startup-library failure-unwind derivatives. Original aggregate remains an independent
# comparison; raw closure selects only one genuine compiled unit per source.
NATIVE_INIT_HASHES = {
    "port-core-native.o": ("core.c", "src/libraries/nvport/core/core.c",
        "9c218913cff6c69dd74a42ac5321ee9e94849d11bf12963206b10f65f8db694d"),
    "tls-native.o": ("tls.c", "src/libraries/tls/tls.c",
        "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c"),
    "thread-state-native.o": ("thread_state.c", "src/kernel/core/thread_state.c",
        "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de"),
    "nvlog-native.o": ("nvlog.c", "src/kernel/diagnostics/nvlog.c",
        "03c9b5a1d79ded64b53f2fd069d2e20a9ecb889ec6f89f1d18ff851482c1c624"),
    "nvlog-printf-native.o": ("nvlog_printf.c", "src/kernel/diagnostics/nvlog_printf.c",
        "9dc3b7e985b9979c00338c5f764fee6fccb688d97252d3ae18142b911b9f63b6"),
    "os-stubs-native.o": ("os_stubs.c", "src/kernel/os/os_stubs.c",
        "f2a170a49b0d78e2d5e7f2362a02067b83fadaf9887ee4b320f5bf947fb4e432"),
    "registry-native.o": ("registry.c", "arch/nvalloc/unix/src/registry.c",
        "aaf57cff951cf235a9a1a0a62592a00f1b8f08157a74b4f1b738d8180c908485"),
}


NATIVE_DRAIN_EVIDENCE = {
    'src/kernel/platform/cpu.c': 'a7e96f291b99c67d535473447871e36fdce48496cf1880b746d3f6a6c558555a',
    'src/kernel/os/os_init.c': '4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287',
    'src/kernel/core/system.c': '418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29',
    'inc/kernel/core/thread_state.h': 'f53c235fb50f681d54e8bd90b39fffd044757156f8ee163af9d022faa87c1ca0',
    'generated/g_system_nvoc.h': '37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77',
    'inc/libraries/containers/map.h': 'a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2',
    'src/libraries/containers/map.c': '40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c',
}
NATIVE_DRAIN_HELPERS = {
    "tls-native.o": "neko_nv_tls_native_entries_empty",
    "thread-state-native.o": "neko_nv_thread_native_drain_ready",
}
# Separate signed SYS-absent probe source evidence. Preserve the original
# raw full-SYS helper provenance and unresolved future gate independently.
NATIVE_PROBE_RETIREMENT_EVIDENCE = {
    "inc/libraries/tls/tls.h": "ea1f2c045270e648b95a433c53fcb0d84bed4f868e8a9dfd15d0dd312fb670a4",
    "inc/libraries/nvlog/nvlog.h": "c1646a10fc1ba59c08fbf4403fa4199c7ed4f76e590ef7a1b3d30274427daa82",
    "../common/inc/nvlog_defs.h": "0159341ad5581e94dfef36403707f77f1c1d1e6a647b832b6c4a967584d0755e",
}
NATIVE_PROBE_CONTEXT = "neko_nv_probe_prepublication_owner_context"
NATIVE_PROBE_HELPERS = {
    "tls-native.o": "neko_nv_tls_probe_entries_empty",
    "thread-state-native.o": "neko_nv_thread_probe_entries_empty",
    "nvlog-native.o": "neko_nv_nvlog_probe_entries_empty",
}


def native_init_provenance(manifest, source_dir, raw_by_name):
    selected = set(raw_by_name) & set(NATIVE_INIT_HASHES)
    if not selected:
        if manifest:
            raise RuntimeError("pinned derivative manifest without derivative providers")
        return {}
    if selected != set(NATIVE_INIT_HASHES) or not manifest:
        raise RuntimeError("all verified native startup-library and platform-table derivatives and provenance required")
    data = json.loads(manifest.read_text())
    raw_drain = data.get("raw_thread_tls_drain_observers", {})
    probe_retirement = data.get("signed_probe_retirement_observers", {})
    if (data.get("vendor_version") != "620.73.04" or data.get("generator_sha256") != hashlib.sha256(
            (source_dir / "native_init_patch.py").read_bytes()).hexdigest() or
            data.get("drain_evidence_inputs") != NATIVE_DRAIN_EVIDENCE or
            raw_drain.get("runtime_proved") is not False or
            raw_drain.get("required_future_gate") != RMAPI_STARTUP_GATE or
            data.get("probe_retirement_evidence_inputs") != NATIVE_PROBE_RETIREMENT_EVIDENCE or
            probe_retirement.get("runtime_proved") is not False or
            probe_retirement.get("required_native_context") != NATIVE_PROBE_CONTEXT):
        raise RuntimeError("unverified native init/drain/probe-retirement observer generator provenance")
    records = data.get("units", [])
    if len(records) != len(NATIVE_INIT_HASHES):
        raise RuntimeError("incomplete native init unit provenance")
    result = {}
    for obj, (generated, original, pinned) in NATIVE_INIT_HASHES.items():
        matches = [r for r in records if r.get("generated") == generated]
        if len(matches) != 1:
            raise RuntimeError(f"ambiguous native derivative provenance: {generated}")
        row = matches[0]
        artifact = raw_by_name[obj]
        if manifest.resolve().parent.parent != artifact.resolve().parent or row.get("original") != original or \
           row.get("original_sha256") != pinned or row.get("generated_sha256") != hashlib.sha256(
               (manifest.parent / generated).read_bytes()).hexdigest() or not row.get("changes"):
            raise RuntimeError(f"unverified native derivative source: {obj}")
        if obj in NATIVE_DRAIN_HELPERS:
            if (nm(artifact).get(NATIVE_DRAIN_HELPERS[obj]) != "T" or
                    nm(artifact, undefined=True).get(RMAPI_STARTUP_GATE) != "U"):
                raise RuntimeError(f"unverified raw-only native owner drain observation: {obj}")
            row = {**row, "pinned_drain_evidence_inputs": data["drain_evidence_inputs"],
                   "raw_thread_tls_drain_observers": raw_drain}
        if obj in NATIVE_PROBE_HELPERS:
            if (nm(artifact).get(NATIVE_PROBE_HELPERS[obj]) != "T" or
                    nm(artifact, undefined=True).get(NATIVE_PROBE_CONTEXT) != "U"):
                raise RuntimeError(f"unverified actual ordinary probe pre-retirement observation: {obj}")
            row = {**row, "pinned_probe_retirement_evidence_inputs": data["probe_retirement_evidence_inputs"],
                   "signed_probe_retirement_observers": probe_retirement}
        result[obj] = row
    return result



# Independent exact source/manifest for the genuine global lock-registry
# lifecycle derivative. The existing startup manifest keeps its own scope.
GPU_LOCK_SOURCE = "src/kernel/core/locks.c"
GPU_LOCK_SHA = "5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62"


def gpu_lock_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("gpu-lock-native.o")
    helper = raw_by_name.get("gpu_lock_boot.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("GPU-lock manifest without actual derivative providers")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual GPU-lock derivative, helper and independent provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if data.get("vendor_version") != "620.73.04" or data.get("generator_sha256") != hashlib.sha256(
            (source_dir / "gpu_lock_patch.py").read_bytes()).hexdigest() or len(rows) != 1:
        raise RuntimeError("unverified GPU-lock derivative generator provenance")
    row = rows[0]
    if (manifest.resolve().parent.parent != obj.resolve().parent or helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != "locks.c" or row.get("original") != GPU_LOCK_SOURCE or
            row.get("original_sha256") != GPU_LOCK_SHA or row.get("generated_sha256") != hashlib.sha256(
                (manifest.parent / "locks.c").read_bytes()).hexdigest() or not row.get("changes") or
            not source_identity(helper, "gpu_lock_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_gpu_lock_boot_check", "neko_nv_gpu_lock_boot_clean",
                                                       "neko_nv_gpu_lock_alloc_fault"))):
        raise RuntimeError("unverified exact native global GPU-lock fixture/derivative")
    return {obj.name: row}


# Actual mandatory native outer lock wrapper over the genuine inner registry.
RM_LOCKS_SOURCE = "src/kernel/core/locks_common.c"
RM_LOCKS_SHA = "ad3b81b1a07b7248d894439ed4e749c3a6b28b9c6b9391e93407c1b5dd08a5f0"
RM_LOCKS_EVIDENCE = {
    "generated/g_os_nvoc.h": "576546b0707c2cd7669b3a8ac38e028b1bdad9b340ebdd81fdec20a61094c33a",
    "inc/kernel/core/locks.h": "b1a1210842e3ee3fe15deea769e0cbf4519144402ba78b537c8b845eba4ee9a8",
}


def rm_locks_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("rm-locks-native.o")
    helper = raw_by_name.get("gpu_lock_boot.o")
    if not obj:
        if manifest or (helper and "neko_nv_rm_locks_boot_check" in nm(helper)):
            raise RuntimeError("actual outer RM locks wrapper derivative missing")
        return {}
    if not helper or not manifest or "gpu-lock-native.o" not in raw_by_name:
        raise RuntimeError("actual RM locks wrapper and inner registry provider/fixture provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 1 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "rm_locks_boot_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != RM_LOCKS_EVIDENCE):
        raise RuntimeError("unverified pinned RM locks wrapper generator/macro evidence")
    row = rows[0]
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != "locks_common.c" or row.get("original") != RM_LOCKS_SOURCE or
            row.get("original_sha256") != RM_LOCKS_SHA or row.get("generated_sha256") != hashlib.sha256(
                (manifest.parent / "locks_common.c").read_bytes()).hexdigest() or not row.get("changes") or
            not source_identity(helper, "gpu_lock_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_rm_locks_boot_check", "neko_nv_gpu_lock_boot_clean")) or
            "neko_nv_rm_locks_native_owned" not in nm(helper, undefined=True)):
        raise RuntimeError("unverified exact native RM locks wrapper/inner ownership fixture")
    return {obj.name: {**row, "pinned_evidence_inputs": data["evidence_inputs"]}}


# Actual pinned singleton empty-storage derivative, not event delivery.
OPLOG_BOOT_SOURCE = "src/kernel/diagnostics/op_event_log.c"
OPLOG_BOOT_SHA = "e7f1d04005b56a6e0b206e036b1e36315c86eaa50c4d7b99edf425514b5b5aa0"


def oplog_boot_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("oplog-native.o")
    helper = raw_by_name.get("oplog_boot.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("operational-event-log manifest without derivative providers")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual operational-event-log derivative, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if data.get("vendor_version") != "620.73.04" or data.get("generator_sha256") != hashlib.sha256(
            (source_dir / "oplog_boot_patch.py").read_bytes()).hexdigest() or len(rows) != 1:
        raise RuntimeError("unverified operational-event-log generator provenance")
    row = rows[0]
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != "op_event_log.c" or row.get("original") != OPLOG_BOOT_SOURCE or
            row.get("original_sha256") != OPLOG_BOOT_SHA or row.get("generated_sha256") != hashlib.sha256(
                (manifest.parent / "op_event_log.c").read_bytes()).hexdigest() or not row.get("changes") or
            not source_identity(helper, "oplog_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_oplog_boot_check",
                "neko_nv_oplog_boot_clean", "neko_nv_oplog_alloc_fault"))):
        raise RuntimeError("unverified exact native operational-event-log fixture/derivative")
    return {obj.name: row}


# Three exact original native child units. The actual class metadata and
# original independent platform/NBSI/default-data implementations remain.
SYS_CHILD_UNITS = {
    "g_platform_nvoc.o": ("g-platform-native.o", "generated/g_platform_nvoc.c",
        "46d09f428e0925b1c5eccba95963f4d8bccea7da4fc1bb10d9b0c74f885d7cd6", "OBJPFM"),
    "g_carveout_mgr_nvoc.o": ("g-carveout-native.o", "generated/g_carveout_mgr_nvoc.c",
        "9368eb839ab1717979d7eed5b2700de980485cf23d4882f985c3394de1de3b55", "CarveoutMgr"),
    "carveout_mgr.o": ("carveout-native.o", "src/kernel/gpu/mem_mgr/carveout_mgr.c",
        "ffd6f15daa0689bff3f4fe3d9c67cea2db323254adc39c151dfbfd587462867e", None),
}
SYS_CHILD_EVIDENCE = {
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "generated/g_platform_nvoc.h": "e84feb4ef4bf05ba454db2205259a6df819ad6da4704cc65f29d1fb7179de57b",
    "generated/g_carveout_mgr_nvoc.h": "694cadeb26d3b8b92c9d9b1120f4029c71673eac1bf69edc4ddd1a2592591ac3",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "inc/kernel/platform/nbsi/nbsi_table.h": "3f10c8630fc5e374a8d8675e4eca2768f4628e43bd905fdee3c66d815cfb2db1",
    "inc/kernel/platform/nbsi/nbsi_read.h": "5cbd32699eb318012acc4eeaf2b6004679cc167019a4641206781e695f1acbb6",
    "src/kernel/platform/platform.c": "7c2dcf0b213a1db1d6118cba63b489a474a2263ff5c73c38bde8aeaf44694c25",
    "src/kernel/platform/nbsi/nbsi_init.c": "53b83770dd0a1c655d529ce508d860666be0805e23b7e15b6d473bbff84efbe1",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
}


def sys_child_class_metadata(cls):
    return {f"__nvoc_class_def_{cls}", f"__nvoc_castinfo__{cls}", f"__nvoc_export_info__{cls}"}


def sys_child_provenance(manifest, source_dir, raw_by_name):
    names = {v[0] for v in SYS_CHILD_UNITS.values()}
    present = names & set(raw_by_name)
    helper = raw_by_name.get("sys_child_boot.o")
    if not present and not helper:
        if manifest:
            raise RuntimeError("private NVOC child manifest without actual providers")
        return {}
    if names != present or not helper or not manifest:
        raise RuntimeError("all three actual NVOC child derivative units, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 3 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "sys_child_boot_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != SYS_CHILD_EVIDENCE or
            not source_identity(helper, "sys_child_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_sys_child_boot_check", "neko_nv_sys_child_boot_clean",
                                                     "neko_nv_sys_child_alloc_fault", "neko_nv_sys_child_mutex_fault"))):
        raise RuntimeError("unverified actual private NVOC child generator/fixture/evidence")
    by_original = {r.get("original"): r for r in rows}
    result = {}
    for original_name, (name, original, pinned, cls) in SYS_CHILD_UNITS.items():
        obj = raw_by_name[name]
        row = by_original.get(original, {})
        generated = Path(original).name
        fault_hook = "neko_nv_sys_child_alloc_fault" if cls else "neko_nv_sys_child_mutex_fault"
        if (manifest.resolve().parent.parent != obj.resolve().parent or
                helper.resolve().parent != obj.resolve().parent or
                row.get("generated") != generated or row.get("original_sha256") != pinned or
                row.get("generated_sha256") != hashlib.sha256(
                    (manifest.parent / generated).read_bytes()).hexdigest() or not row.get("changes") or
                fault_hook not in nm(obj, undefined=True) or
                (cls and not all(nm(obj).get(n) == "R" for n in sys_child_class_metadata(cls)))):
            raise RuntimeError(f"unverified actual NVOC child source derivative: {name}")
        result[name] = {**row, "pinned_evidence_inputs": data["evidence_inputs"]}
    return result


# Actual Fabric class and sentinel-corrected constructor, with original
# policy/assertions and empty real map/list ownership only in the probe.
FABRIC_CHILD_UNITS = {
    "g_fabric_nvoc.o": ("g-fabric-native.o", "generated/g_fabric_nvoc.c", "a63c02b9a2ec0eafc25afd3f2dc13ef367a0604a55bbad89c6773793c6c8def2", "Fabric"),
    "fabric.o": ("fabric-native.o", "src/kernel/compute/fabric.c", "536f896a87c68ea8c9e515c70e4694e169e0f5a5d161ebc51f14e58949d66c4f", None),
}
FABRIC_CHILD_EVIDENCE = {
    "generated/g_fabric_nvoc.h": "c919776632e9b2763d2f9d8a5493e76fe6ae92ddbc8b882a9a39792a77be45b0",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "src/libraries/containers/multimap.c": "76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
}


def fabric_child_provenance(manifest, source_dir, raw_by_name):
    names = {v[0] for v in FABRIC_CHILD_UNITS.values()}
    present = names & set(raw_by_name)
    helper = raw_by_name.get("fabric_child_boot.o")
    if not present and not helper:
        if manifest:
            raise RuntimeError("private Fabric child manifest without actual providers")
        return {}
    if names != present or not helper or not manifest:
        raise RuntimeError("both actual Fabric derivative units, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 2 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "fabric_child_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != FABRIC_CHILD_EVIDENCE or
            not source_identity(helper, "fabric_child_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_fabric_child_boot_check", "neko_nv_fabric_child_boot_clean",
                "neko_nv_fabric_child_object_fault", "neko_nv_fabric_child_lock_fault"))):
        raise RuntimeError("unverified actual private Fabric child generator/fixture/evidence")
    by_original = {r.get("original"): r for r in rows}
    result = {}
    for original_name, (name, original, pinned, cls) in FABRIC_CHILD_UNITS.items():
        obj = raw_by_name[name]
        row = by_original.get(original, {})
        generated = Path(original).name
        hook = "neko_nv_fabric_child_object_fault" if cls else "neko_nv_fabric_child_lock_fault"
        if (manifest.resolve().parent.parent != obj.resolve().parent or helper.resolve().parent != obj.resolve().parent or
                row.get("generated") != generated or row.get("original_sha256") != pinned or
                row.get("generated_sha256") != hashlib.sha256(
                    (manifest.parent / generated).read_bytes()).hexdigest() or not row.get("changes") or
                hook not in nm(obj, undefined=True) or
                (cls and not all(nm(obj).get(n) == "R" for n in sys_child_class_metadata(cls)))):
            raise RuntimeError(f"unverified actual Fabric source derivative: {name}")
        result[name] = {**row, "pinned_evidence_inputs": data["evidence_inputs"]}
    return result


# The actual original GPU manager constructor/destructor and genuine
# architecture class/HAL dependencies are NOT replaced. Only this exact
# generated object allocator has the scoped private refusal seam.
GPUMGR_CHILD_SOURCE = "generated/g_gpu_mgr_nvoc.c"
GPUMGR_CHILD_SHA = "00fc2d6386f0b38dd50f5929b1cb08993cb5c96eba2fa5e476e57f9a65543d7b"
GPUMGR_CHILD_EVIDENCE = {
    "generated/g_gpu_mgr_nvoc.h": "11fa9328eff2b898bb3baa151306ffe58100ab338b4c5ad01a0916b76081a885",
    "src/kernel/gpu_mgr/gpu_mgr.c": "5622a88eebd6dc4ef5712360a7d806da600c56066163f72b896f367277fa32b6",
    "src/kernel/core/system.c": "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "generated/g_object_nvoc.h": "8d962b70f3c988a27a0d5bf5ed7e0e38124f5ef87775602da063e8fecd749c8b",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "generated/g_gpu_arch_nvoc.c": "d1456d86959fd4b173daac8deed0ca865ba0afa1ced5631adc485a910b6a147b",
    "generated/g_gpu_arch_nvoc.h": "c6d63dedd4a3ef3dc92fbd877f03de94b69f40e3b18fa1cf215d396957046269",
    "src/kernel/gpu/gpu_arch.c": "ff39bab3690dc8f2c388e1b8b255ea0a7f29975ae8a3810e26502ed290ccc5c3",
    "generated/g_gpu_halspec_nvoc.c": "1cd26fd696d2ac7bf76ad61529063eaf1e68206e41260c62bcab8b64ac5fc975",
    "generated/g_gpu_halspec_nvoc.h": "8a0ae8b0d2509a9fa31e90e51ece9294935271bc6a3adcc1fdf70b3521a92f0e",
    "generated/g_chips2halspec_nvoc.c": "8e213d10ec5048c94801a579992db1ca2bf5da9add0099855c5544cde7d9f7f7",
    "../common/sdk/nvidia/inc/ctrl/ctrlc56f.h": "d9ccc3bdb040d3a2eeaca1638c88e005d9d099cf14499a91779b66570b0129bf",
    "src/kernel/gpu/arch/hopper/kern_gpu_arch_gh100.c": "aed864386374d611ed728b4aedfffe14cb6226942c7d2b2109f81640e448e23b",
    "src/kernel/gpu/arch/turing/kern_gpu_arch_tu102.c": "0a88e0972442d478f8e8932f79a4bd92b4ac78865d92ce18d751e4fcf1d13b7b",
    "src/kernel/gpu/arch/t23x/kern_gpu_arch_t234d.c": "34b1dfa35ce4c4abdb3112239d548cdf29d7f64896d1b3a55da00b0e5690b300",
    "src/kernel/gpu/arch/blackwell/kern_gpu_arch_gb10b.c": "504dcb570997bf5c32078f21573a8edd820f7d99850bd3f1bce55feff5c0b8b9",
}
GPUMGR_ORIGINAL_UNITS = {
    "gpu_mgr.o": ("gpu_mgr.c", {"gpumgrConstruct_IMPL", "gpumgrDestruct_IMPL", "gpumgrRegisterGpuId"}, ()),
    "g_gpu_arch_nvoc.o": ("g_gpu_arch_nvoc.c", {"__nvoc_objCreateDynamic_GpuArch"}, ("GpuArch",)),
    "g_gpu_halspec_nvoc.o": ("g_gpu_halspec_nvoc.c", {"__nvoc_ctor_GpuHalspecOwner"}, ("GpuHalspecOwner",)),
    "g_chips2halspec_nvoc.o": ("g_chips2halspec_nvoc.c", {"__nvoc_init_halspec_ChipHal", "__nvoc_init_halspec_TegraChipHal"}, ()),
    "gpu_arch.o": ("gpu_arch.c", {"gpuarchConstruct_IMPL"}, ()),
    "kern_gpu_arch_gh100.o": ("kern_gpu_arch_gh100.c", {"gpuarchGetSystemPhysAddrWidth_GH100"}, ()),
    "kern_gpu_arch_tu102.o": ("kern_gpu_arch_tu102.c", {"gpuarchGetSystemPhysAddrWidth_TU102"}, ()),
    "kern_gpu_arch_t234d.o": ("kern_gpu_arch_t234d.c", {"gpuarchGetSystemPhysAddrWidth_T234D"}, ()),
    "kern_gpu_arch_gb10b.o": ("kern_gpu_arch_gb10b.c", {"gpuarchGetSystemPhysAddrWidth_GB10B", "gpuarchGetDmaAddrWidth_GB10B", "gpuarchGetGpcFuseStatusOffset_GB10B"}, ()),
}


def gpumgr_child_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("g-gpumgr-native.o")
    helper = raw_by_name.get("gpumgr_child_boot.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("private GPU manager child manifest without provider")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual private GPU manager generated derivative, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 1 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "gpumgr_child_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != GPUMGR_CHILD_EVIDENCE):
        raise RuntimeError("unverified pinned actual GPU manager child generator/evidence")
    row = rows[0]
    generated = manifest.parent / "g_gpu_mgr_nvoc.c"
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != generated.name or row.get("original") != GPUMGR_CHILD_SOURCE or
            row.get("original_sha256") != GPUMGR_CHILD_SHA or row.get("generated_sha256") != hashlib.sha256(
                generated.read_bytes()).hexdigest() or not row.get("changes") or
            "neko_nv_gpumgr_child_alloc_fault" not in nm(obj, undefined=True) or
            not all(nm(obj).get(n) == "R" for n in sys_child_class_metadata("OBJGPUMGR")) or
            not source_identity(helper, "gpumgr_child_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_gpumgr_child_boot_check",
                "neko_nv_gpumgr_child_boot_clean", "neko_nv_gpumgr_child_alloc_fault"))):
        raise RuntimeError("unverified exact native generated GPU manager child fixture/derivative")
    return {obj.name: {**row, "pinned_evidence_inputs": data["evidence_inputs"]}}


# One exact system source lineage: the existing genuine g_pSys and original
# checked OS registry status boundary, plus the private typed cache storage.
SYSTEM_EXPORT_SOURCE = "src/kernel/core/system.c"
SYSTEM_EXPORT_SHA = "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29"
SYSTEM_EXPORT_EVIDENCE = {
    "generated/g_system_nvoc.h": "37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77",
    "generated/g_system_nvoc.c": "d1880d86731f0df26e9d9736a2961a922e6adb32e59da6b74b4b9c8104f99a52",
    "src/libraries/containers/multimap.c": "76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7",
    "src/libraries/containers/map.c": "40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c",
    "src/kernel/mem_mgr/mem_export.c": "5e65d8a8d3965e5d2fe998ebbc9e1b9bc91d30b81a4d5a2c338d63fdf386b21c",
    "generated/g_object_nvoc.c": "a2fda394bc0ca25a93c041b57492521c1d07dfb0adfd4a0198662866ce07ad9a",
    "src/libraries/nvoc/src/runtime.c": "2ec8b55992388d74a8e11058f6d4aea8011f9905e21b9add850f3aa52c6109a1",
    "inc/kernel/diagnostics/tracer.h": "1d931af25a26549a9a45dfe9cbd9320fcb48e44e7cd3e478bced76cc1dbd213d",
    "arch/nvalloc/unix/src/os.c": "b773ec615228c5bc8188b14ec69036e47b55e83c60c6deaf23f5514eb77328c5",
    "arch/nvalloc/unix/include/nv.h": "3af6bbd7e441bc4b7de6c3ae01651f6e5044aa96198c281d11c09062e61443d8",
    "../../kernel-open/common/inc/nv.h": "d662d734a90790fbdf0a2ae2562ab06fb31427f6c3e8f3aca89ae74fcc42f75a",
    "src/libraries/tls/tls.c": "93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c",
    "src/kernel/diagnostics/nvlog.c": "03c9b5a1d79ded64b53f2fd069d2e20a9ecb889ec6f89f1d18ff851482c1c624",
    "inc/libraries/nvlog/nvlog.h": "c1646a10fc1ba59c08fbf4403fa4199c7ed4f76e590ef7a1b3d30274427daa82",
    "src/kernel/platform/cpu.c": "a7e96f291b99c67d535473447871e36fdce48496cf1880b746d3f6a6c558555a",
    "src/kernel/os/os_init.c": "4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287",
    "inc/kernel/core/thread_state.h": "f53c235fb50f681d54e8bd90b39fffd044757156f8ee163af9d022faa87c1ca0",
    "src/kernel/rmapi/rmapi_finn.c": "145093f64a5f05eceef22945e68076f96b89ffea7e76f3a8780f238664a1e0b9",
    "src/kernel/rmapi/client_resource.c": "47242cc34a3243996de7307bbc5c917a1f81361db7c43cf5065722ed55805c8a",
    "src/libraries/resserv/src/rs_resource.c": "3d12bd6b6fe779c96820536bd2191baacbdf77499c95399912b30683739068e0",
    "inc/kernel/rmapi/client_resource.h": "20cf555a8f3d1b6ded94cb0721ca2796e3e8f4c98d67a2f10730513893aa6b94",
    "inc/libraries/containers/map.h": "a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2",
    "src/kernel/rmapi/rmapi.c": "3d58ca588e3724726c0f8c896e2f23b83d4e0a0fed95ea6aa72de521f9061146",
    "src/kernel/rmapi/alloc_free.c": "8286269c4e0976e412edb49d26ed01012c5b97549e4b714843824fefea2c4e2a",
    "src/kernel/rmapi/client.c": "354fe72957311759894dde4a68f566f811b39d17717fa58c0a82e57f5e94a347",
    "src/kernel/rmapi/param_copy.c": "dc531fc5b24ed724034d5550ab9ef35bb83e763d6186d8faef6170ba01933dc5",
    "src/kernel/rmapi/entry_points.h": "0ab351520f42e7dc9006bd57cc4b69faa9da501dd093adb6c85c611caefa8177",
    "src/kernel/rmapi/resource_list.h": "016712d5f7f8af20ca9a02caefe22e39200872b7a055ceb773bfc23a9b688235",
    "src/libraries/resserv/src/rs_server.c": "05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d",
    "src/libraries/resserv/src/rs_client.c": "84d19974a66cedc86d828bafc000e551b9db15412a4266a262734f4f1565636c",
    "generated/g_rs_server_nvoc.h": "2fcdb72126a3c3962dd7a269b8115e3f2c342293a9b08ec208076ecc275d9086",
    "generated/g_rs_client_nvoc.h": "e5ed7021efc08b87c090ee4c8aacbdb571310542841cbee6427960212783d53a",
    "generated/g_rs_resource_nvoc.h": "f55109769342a8531ffcd322e1b430be99ef63e495ae3de51f48cb582fef0695",
    "generated/g_client_nvoc.h": "6141d1de010537e6590afe4bd8990ec28cddd2eb55d83d0bdd763816c1fd08db",
    "generated/g_client_resource_nvoc.h": "2f157322c7a1fdbe0fbef73f86816c24d3d57fd785e661680a2af66dbe452857",
    "generated/g_resserv_nvoc.h": "8e68935bd6fb1544e494070b1c1c1203c716431d7bc4773528007ed3f96e032e",
    "src/kernel/diagnostics/op_event_log.c": "e7f1d04005b56a6e0b206e036b1e36315c86eaa50c4d7b99edf425514b5b5aa0",
    "src/kernel/core/thread_state.c": "bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de",
    "src/kernel/core/locks_common.c": "ad3b81b1a07b7248d894439ed4e749c3a6b28b9c6b9391e93407c1b5dd08a5f0",
    "src/kernel/core/locks.c": "5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62",
    "arch/nvalloc/unix/src/osinit.c": "5553d4ec16eccf46a1a3da16b0396e576ffd3c5bb7073a66b73c0c863a780847",
    "arch/nvalloc/unix/src/registry.c": "aaf57cff951cf235a9a1a0a62592a00f1b8f08157a74b4f1b738d8180c908485",
    "arch/nvalloc/unix/include/osapi.h": "1b022b455f5cba3c3f51b65ba3f33a09200ad81c5105b49ccc0de4da1ba4c902",
    "src/libraries/containers/list.c": "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
    "inc/libraries/containers/list.h": "1a9d50463b9356fd4e90feda7412e02b9577b07c9e232c8f218da0c037bc58d2",
    "inc/libraries/containers/multimap.h": "9425b606882c48d145652a99ba83cdc2e1155f49979eea08b05a028d4df1502e",
}
SYSTEM_LATE_PRE_RETIRE_OBSERVERS = ["neko_nv_thread_native_drain_ready",
                                    "neko_nv_tls_native_entries_empty", "neko_nv_nvlog_native_ready"]
SYSTEM_LATE_RAW_IMPORTS = {"neko_nv_full_rm_startup_exclusive", "neko_nv_rmapi_empty_owned",
                           "neko_nv_rmapi_shutdown_empty_owned", "rmapiAllocWithHandle",
                           "rmapiFree", "RmDestroyRegistry", *SYSTEM_LATE_PRE_RETIRE_OBSERVERS}
SYSTEM_EXPORT_CALLER = "    status = osRmInitRm();\n    if (status != NV_OK)\n        goto failed;"


def system_export_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("system-export-native.o")
    helper = raw_by_name.get("sys_export_cache_boot.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("system cache manifest without actual derivative providers")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual typed system cache derivative, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    raw_late = data.get("raw_late_failure", {})
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 1 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "system_export_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != SYSTEM_EXPORT_EVIDENCE or
            raw_late.get("runtime_proved") is not False or
            raw_late.get("required_future_gate") != RMAPI_STARTUP_GATE or
            raw_late.get("required_pre_retirement_observers") != SYSTEM_LATE_PRE_RETIRE_OBSERVERS or
            raw_late.get("tls_ref_transition") != [2, 1]):
        raise RuntimeError("unverified pinned system cache generator/evidence provenance")
    row = rows[0]
    generated = manifest.parent / "system.c"
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != "system.c" or row.get("original") != SYSTEM_EXPORT_SOURCE or
            row.get("original_sha256") != SYSTEM_EXPORT_SHA or row.get("generated_sha256") != hashlib.sha256(
                generated.read_bytes()).hexdigest() or not row.get("changes") or
            row.get("preserved_os_registry_status_caller") is not True or
            row.get("raw_early_child_failure_runtime_proved") is not False or
            generated.read_text().count(SYSTEM_EXPORT_CALLER) != 1 or
            not {"neko_nv_caps_root_check", "nvidia_caps_root", "objGetChild_IMPL"} <= set(nm(obj, undefined=True)) or
            not all(nm(obj, undefined=True).get(n) == "U" for n in SYSTEM_LATE_RAW_IMPORTS) or
            nm(obj).get("g_pSys") != "B" or
            not source_identity(helper, "sys_export_cache_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_sys_export_cache_boot_check",
                "neko_nv_sys_export_cache_boot_clean", "neko_nv_sys_export_cache_alloc_fault",
                "neko_nv_sys_export_cache_fixture_allowed"))):
        raise RuntimeError("unverified exact native typed system cache fixture/derivative")
    return {obj.name: {**row, "pinned_evidence_inputs": data["evidence_inputs"],
                       "raw_late_failure": raw_late}}


# Actual private resource-server storage is retained in the signed adapter;
# its two complete vendor derivatives replace exactly the corresponding raw
# units. Full clients, authorization and catalogue are never signed roots.
SERVER_BOOT_UNITS = {
    "rs-server-native.o": ("rs_server.c", "src/libraries/resserv/src/rs_server.c",
        "05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d"),
    "sharing-native.o": ("sharing.c", "src/kernel/rmapi/sharing.c",
        "5a5ae078e433e4d816d94edc7cc13157b7e1a2c2bdb953a3bc20c54646679634"),
}
SERVER_BOOT_EVIDENCE = {
    "src/libraries/containers/list.c":
        "3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc",
}


def server_boot_provenance(manifest, source_dir, raw_by_name):
    selected = set(raw_by_name) & set(SERVER_BOOT_UNITS)
    helper = raw_by_name.get("server_boot.o")
    if not selected and not helper:
        if manifest:
            raise RuntimeError("server storage manifest without actual derivatives")
        return {}
    if selected != set(SERVER_BOOT_UNITS) or not helper or not manifest:
        raise RuntimeError("both exact server storage derivatives, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "server_boot_patch.py").read_bytes()).hexdigest() or
            data.get("evidence_inputs") != SERVER_BOOT_EVIDENCE or
            len(rows) != len(SERVER_BOOT_UNITS) or not source_identity(helper, "server_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_server_boot_check",
                "neko_nv_server_boot_clean", "neko_nv_server_fixture_owns", "neko_nv_server_alloc_fault"))):
        raise RuntimeError("unverified exact server storage generator/fixture provenance")
    result = {}
    for obj, (generated, original, pinned) in SERVER_BOOT_UNITS.items():
        matches = [r for r in rows if r.get("generated") == generated]
        if len(matches) != 1:
            raise RuntimeError(f"ambiguous server storage derivative provenance: {generated}")
        row = matches[0]
        artifact = raw_by_name[obj]
        if (manifest.resolve().parent.parent != artifact.resolve().parent or
                helper.resolve().parent != artifact.resolve().parent or
                row.get("original") != original or row.get("original_sha256") != pinned or
                row.get("generated_sha256") != hashlib.sha256(
                    (manifest.parent / generated).read_bytes()).hexdigest() or not row.get("changes")):
            raise RuntimeError(f"unverified exact server storage derivative: {obj}")
        result[obj] = {**row, "pinned_evidence_inputs": data["evidence_inputs"]}
    return result


# Raw-only exact status correction, with unchanged pinned caller proof.
OSINIT_REGISTRY_SOURCE = "arch/nvalloc/unix/src/osinit.c"
OSINIT_REGISTRY_SHA = "5553d4ec16eccf46a1a3da16b0396e576ffd3c5bb7073a66b73c0c863a780847"
OSINIT_REGISTRY_CALLER = "src/kernel/core/system.c"
OSINIT_REGISTRY_CALLER_SHA = "418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29"


def osinit_registry_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("osinit-registry-native.o")
    if not obj:
        if manifest:
            raise RuntimeError("OS registry status manifest without actual derivative")
        return {}
    if not manifest:
        raise RuntimeError("raw-only OS registry status derivative provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    if (data.get("vendor_version") != "620.73.04" or len(rows) != 1 or
            data.get("generator_sha256") != hashlib.sha256(
                (source_dir / "osinit_registry_patch.py").read_bytes()).hexdigest()):
        raise RuntimeError("unverified raw-only OS registry generator provenance")
    row = rows[0]
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            row.get("generated") != "osinit.c" or row.get("original") != OSINIT_REGISTRY_SOURCE or
            row.get("original_sha256") != OSINIT_REGISTRY_SHA or
            row.get("pinned_status_caller") != OSINIT_REGISTRY_CALLER or
            row.get("pinned_status_caller_sha256") != OSINIT_REGISTRY_CALLER_SHA or
            row.get("generated_sha256") != hashlib.sha256(
                (manifest.parent / "osinit.c").read_bytes()).hexdigest() or
            row.get("changes") != ["propagate actual RmInitRegistry failure to original system constructor status boundary"] or
            "RmInitRegistry" not in nm(obj, undefined=True)):
        raise RuntimeError("unverified exact native OS registry status propagation")
    return {obj.name: row}


# Exact separate provenance for the actual global RM API lock lifecycle.
RMAPI_LOCK_SOURCE = "src/kernel/rmapi/rmapi.c"
RMAPI_LOCK_SHA = "3d58ca588e3724726c0f8c896e2f23b83d4e0a0fed95ea6aa72de521f9061146"
RMAPI_STARTUP_GATE = "neko_nv_full_rm_startup_exclusive"
RMAPI_LOCK_EVIDENCE = {
    'src/libraries/tls/tls.c': '93616683de4ac1c51d458c7c3f25f7ecee3ddae06e3c22e2bae7a84fd61c8f9c',
    'inc/kernel/core/printf.h': '50c2117372d7f07c79ca3aa3d3458bb85ade0646eb37c41f84d8fcd203c08ae3',
    'inc/kernel/core/locks.h': 'b1a1210842e3ee3fe15deea769e0cbf4519144402ba78b537c8b845eba4ee9a8',
    'src/kernel/core/system.c': '418f7bef6ca255f5a9e6a9e3cff2f011adfe6968b7f07d5ff5772c8ff5f41b29',
    'src/libraries/resserv/src/rs_server.c': '05686ef2fd24b3744c958b6ff0826376cfef42d64076243eda1b2c22c5c5f48d',
    'src/kernel/rmapi/alloc_free.c': '8286269c4e0976e412edb49d26ed01012c5b97549e4b714843824fefea2c4e2a',
    'src/kernel/rmapi/client.c': '354fe72957311759894dde4a68f566f811b39d17717fa58c0a82e57f5e94a347',
    'generated/g_client_nvoc.h': '6141d1de010537e6590afe4bd8990ec28cddd2eb55d83d0bdd763816c1fd08db',
    'generated/g_system_nvoc.h': '37d1deed2d3154df4b45785154991c77f7aa272b94d9c247d07124141182be77',
    'generated/g_gpu_mgr_nvoc.h': '11fa9328eff2b898bb3baa151306ffe58100ab338b4c5ad01a0916b76081a885',
    'src/kernel/gpu_mgr/gpu_mgr.c': '5622a88eebd6dc4ef5712360a7d806da600c56066163f72b896f367277fa32b6',
    'src/kernel/core/locks.c': '5fe7602495678926921119c3c69a03b4febc243fc53e7e52000bc661a3a5ee62',
    'src/kernel/core/thread_state.c': 'bf8738910a40463632d1ffb42d63689318152858e228ca9376b6d3ddbba569de',
    'src/libraries/containers/list.c': '3758b82c26dd95daa47be41a6bbe9ffb690b417d1599182b5fdc77fd6e298edc',
    'src/libraries/containers/multimap.c': '76a1b6b323b7c1a183d3860cb3930dadb688ce545f8700e55ce58047f72827e7',
    'src/libraries/containers/map.c': '40c3f3906053a4f13dd43bd9d03a079428d8c5346fabd7f399c9402dd9d2d77c',
    'inc/libraries/containers/list.h': '1a9d50463b9356fd4e90feda7412e02b9577b07c9e232c8f218da0c037bc58d2',
    'inc/libraries/containers/multimap.h': '9425b606882c48d145652a99ba83cdc2e1155f49979eea08b05a028d4df1502e',
    'inc/libraries/containers/map.h': 'a558fd93b36e8dfbd64d8ec6d54643b762cb499ff92aeb7de646cd6daebfc4a2',
    'src/kernel/rmapi/resource_desc.c': 'a28a419e5f12a44acdad3203fe639b22a730759e194e19cf3aac51b731ecb9f1',
    'src/kernel/rmapi/resource_list.h': '016712d5f7f8af20ca9a02caefe22e39200872b7a055ceb773bfc23a9b688235',
    'src/kernel/rmapi/rmapi_cache.c': 'f4bbcdf4d307cce48bab69add32fc4492c19349b5a5a1b890dd312e0bf5ceff3',
}


def rmapi_lock_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("rmapi-lock-native.o")
    helper = raw_by_name.get("rmapi_lock_boot.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("RM API lock manifest without derivative providers")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual RM API lock derivative, fixture and provenance required")
    data = json.loads(manifest.read_text())
    rows = data.get("units", [])
    raw_tls = data.get("raw_tls_acquire_failure", {})
    raw_startup = data.get("raw_rmapi_startup_rollback", {})
    if (data.get("vendor_version") != "620.73.04" or data.get("generator_sha256") != hashlib.sha256(
            (source_dir / "rmapi_lock_patch.py").read_bytes()).hexdigest() or len(rows) != 1 or
            data.get("evidence_inputs") != RMAPI_LOCK_EVIDENCE or
            raw_tls.get("runtime_proved") is not False or
            raw_startup.get("runtime_proved") is not False or
            raw_startup.get("required_future_gate") != RMAPI_STARTUP_GATE):
        raise RuntimeError("unverified RM API lock/startup generator provenance")
    row = rows[0]
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("generated") != "rmapi.c" or row.get("original") != RMAPI_LOCK_SOURCE or
            row.get("original_sha256") != RMAPI_LOCK_SHA or row.get("generated_sha256") != hashlib.sha256(
                (manifest.parent / "rmapi.c").read_bytes()).hexdigest() or not row.get("changes") or
            not source_identity(helper, "rmapi_lock_boot.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_rmapi_lock_boot_check",
                "neko_nv_rmapi_lock_boot_clean", "neko_nv_rmapi_lock_fault")) or
            not all(nm(obj).get(n) == "T" for n in ("neko_nv_rmapi_empty_owned",
                "neko_nv_rmapi_shutdown_empty_owned")) or
            nm(obj, undefined=True).get(RMAPI_STARTUP_GATE) != "U"):
        raise RuntimeError("unverified exact native RM API lock fixture/raw startup derivative")
    return {obj.name: {**row, "pinned_evidence_inputs": data["evidence_inputs"],
                       "raw_tls_acquire_failure": raw_tls,
                       "raw_rmapi_startup_rollback": raw_startup}}


# Exact original plus the three pinned NULL-GPU registry fallback call-site
# inputs that establish the narrow equivalent Base lookup. No source files
# are omitted from the independent upstream baseline.
RMAPI_CACHE_SOURCE = "src/kernel/rmapi/rmapi_cache.c"
RMAPI_CACHE_INPUTS = {
    RMAPI_CACHE_SOURCE: "f4bbcdf4d307cce48bab69add32fc4492c19349b5a5a1b890dd312e0bf5ceff3",
    "src/kernel/os/os_init.c": "4ad9881215cd1ca5dd814ad4568a55008f2920fd3c0c5b642c3403de4ed6d287",
    "src/kernel/platform/nbsi/nbsi_osrg.c": "fd7d4b0b9d1a888ab48fbca0a059196fb894ae892f1e22275136d286d79582ed",
    "src/kernel/platform/nbsi/nbsi_init.c": "53b83770dd0a1c655d529ce508d860666be0805e23b7e15b6d473bbff84efbe1",
}


def rmapi_cache_provenance(manifest, source_dir, raw_by_name):
    obj = raw_by_name.get("rmapi-cache-native.o")
    helper = raw_by_name.get("rmapi_cache_os.o")
    if not obj and not helper:
        if manifest:
            raise RuntimeError("RMAPI cache manifest without derivative providers")
        return {}
    if not obj or not helper or not manifest:
        raise RuntimeError("actual RMAPI cache derivative, helper and provenance required")
    row = json.loads(manifest.read_text())
    generated = "rmapi-cache-native.c"
    if (manifest.resolve().parent.parent != obj.resolve().parent or
            helper.resolve().parent != obj.resolve().parent or
            row.get("version") != "620.73.04" or row.get("inputs") != RMAPI_CACHE_INPUTS or
            row.get("output") != generated or row.get("sha256") != hashlib.sha256(
                (manifest.parent / generated).read_bytes()).hexdigest() or not row.get("changes") or
            not source_identity(helper, "rmapi_cache_os.c") or
            not all(nm(helper).get(n) == "T" for n in ("neko_nv_rmapi_cache_fixture",
                "neko_nv_rmapi_cache_fixture_status", "neko_nv_rmapi_cache_boot_clean",
                "neko_nv_rmapi_cache_alloc_fault"))):
        raise RuntimeError("unverified exact native RMAPI cache fixture/derivative")
    # The build's exact generator --verify replays all four source hashes and
    # the manifest bytes. Record its actual digest alongside that provenance.
    return {obj.name: {"original": RMAPI_CACHE_SOURCE,
                       "original_sha256": RMAPI_CACHE_INPUTS[RMAPI_CACHE_SOURCE],
                       "pinned_callsite_inputs": row["inputs"],
                       "generated": generated, "generated_sha256": row["sha256"],
                       "generator_sha256": hashlib.sha256(
                           (source_dir / "rmapi_cache_patch.py").read_bytes()).hexdigest(),
                       "changes": row["changes"]}}


def source_identity(path, filename):
    output = subprocess.run(["llvm-readelf", "-s", str(path)], check=True,
                            stdout=subprocess.PIPE, text=True).stdout
    return any(" FILE " in line and line.split()[-1] == filename for line in output.splitlines())


def priority(name):
    if "random_bytes" in name:
        return "authenticated-entropy"
    if any(x in name for x in ("queue_work", "nano_timer", "schedule_uvm", "wait_queue", "wait_interruptible")):
        return "deferred-work-and-timers"
    if any(x in name for x in ("_cap_", "administrator", "check_access", "_pid", "_euid", "file_private", "user_mapping", "file_va")) or name == "nvidia_caps_root":
        return "authorization-and-process-file-lifetime"
    if any(x in name for x in ("dma_", "iommu", "_pages", "sgt", "cache_", "_page", "_map_", "offline_page")):
        return "memory-dma-and-cache-ownership"
    if any(x in name for x in ("acpi_", "pci_", "screen", "chassis", "gpu_accessible", "gpu_os_info", "s0ix", "audio_dynamic")):
        return "platform-device-provenance"
    if any(x in name for x in ("os_cc_", "cgroup_", "vgpu", "vgx", "nvswitch", "grid_", "imex_", "fabric", "soc_", "tegra")):
        return "optional-feature-provenance"
    return "other-native-abi"


# Explicit call-site review of the remaining native imports. This is a
# semantic planning inventory, not a decision to replace a missing function
# by a success/false stub. Optional contracts only apply after the native OS
# proves that the exact capability is absent; a real owner is still required
# for any reachable allocation, authorization, or hardware operation.
REVIEWED_BOUNDARIES = (
    ("future-native-integration-gate", "full-rm-owner-authorization",
     "Explicit native post-init readiness and full device queue owner predicates; not vendor imports, never fake success",
     "neko_nv_full_rm_work_ready neko_nv_full_rm_device_work_ready"),
    ("future-native-integration-gate", "full-rm-startup-exclusive-owner",
     "rmapi.c: rmapiInitialize and empty startup rollback require actual current SYS, initializer thread and nonrecycled loader owner receipt with no admitted external producers",
     RMAPI_STARTUP_GATE),
    ("desktop-core-or-client", "early-static-config",
     "system.c: sysConstruct -> _sysInitStaticConfig; os.c: osInitSystemStaticConfig; battery requires ACPI device walk and _BIX/_BIF, not SMBIOS absence",
     "nv_acpi_is_battery_present nv_is_chassis_notebook"),
    ("desktop-core-or-client", "system-platform-detection",
     "system.c: _sysNvSwitchDetection; osinit.c: rm_check_s0ix_regkey_and_platform_support; require genuine platform facts, not guessed false",
     "os_is_nvswitch_present nv_platform_supports_s0ix"),
    ("desktop-core-or-client", "system-capability-registration",
     "system.c: _sysCreateOs -> osRmCapRegisterSys and reverse unregister; actual owned metadata root and hierarchy",
     "nvidia_caps_root os_nv_cap_create_dir_entry os_nv_cap_create_file_entry os_nv_cap_destroy_entry"),
    ("desktop-core-or-client", "authenticated-entropy",
     "os.c: random byte wrapper; libspdm crypt RNG and authenticated GPU/NVLink consumers; actual entropy or explicit failure, never a substitute",
     "os_get_random_bytes libspdm_random_bytes"),
    ("desktop-core-or-client", "deferred-rm-execution",
     "osapi.c: rm_execute_work_item -> RmExecuteWorkItem; locks_common.c: workItemLocksAcquire/Release uses actual system/API/GPU lock state; no pre-OBJSYS callback",
     "os_queue_work_item os_flush_work_queue os_is_queue_flush_ongoing"),
    ("desktop-core-or-client", "typed-process-resource-lifetime",
     "os.c and nv.c: real file-private references, current fd membership for GPU accessibility, VA association and per-open events; not PCI-presence proxies",
     "nv_get_file_private nv_put_file_private nv_get_state_ptr_from_nvfp nv_match_gpu_os_info nv_is_gpu_accessible nv_acquire_file_va nv_release_file_va nv_post_event"),
    ("desktop-core-or-client", "authorization",
     "os.c: osRmCapAcquire/Release; nv-caps.c: validate actual descriptor, retain duplicated descriptor and close only that owned reference; metadata does not authorize",
     "os_nv_cap_validate_and_dup_fd os_nv_cap_close_fd nv_acquire_fabric_mgmt_cap"),
    ("desktop-core-or-client", "operational-event-delivery",
     "nv-report-gpu-op-event.c: valid event level dispatches actual tracepoint; diagnostic sink is not evidence of core or hardware initialization",
     "nv_emit_tracepoint_gpu_op_event"),
    ("optional-feature-contract", "acpi-method-transport",
     "nv-acpi.c: no-ACPI branch returns NV_ERR_NOT_SUPPORTED for these status APIs; real laptop/display/VBIOS paths may still require methods; battery Boolean is separately required",
     "nv_acpi_ddc_method nv_acpi_dod_method nv_acpi_dsm_method nv_acpi_mux_method nv_acpi_rom_method"),
    ("optional-feature-contract", "acpi-method-registration-and-power-query",
     "nv-acpi.c no-NV_LINUX_ACPI_EVENTS_SUPPORTED: handlesPresent=0, no registered method to uninit; power source/upstream D3cold DSM NOT_SUPPORTED leaving outputs unchanged; osinit.c RmInitAcpiMethods and dynamic-power.c RmAcpiD3ColdDsm consume actual contract; not physical battery or successful power change",
     "nv_acpi_methods_init nv_acpi_methods_uninit nv_acpi_get_powersource nv_acpi_d3cold_dsm_for_upstream_port"),
    ("optional-feature-contract", "runtime-pm-service-availability",
     "nv.c !NV_PM_RUNTIME_AVAILABLE: false dynamic power availability and no service for allow/disallow; dynamic-power.c rm_init_dynamic_power_management sets NEVER; os-interface.c suspend notifier desire only when available (nv-reg.h), native has no such registration service; never a successful suspend/resume",
     "nv_dynamic_power_available nv_allow_runtime_suspend nv_disallow_runtime_suspend os_supports_kernel_suspend_notifiers"),
    ("optional-feature-contract", "i2c-adapter-registration-service",
     "nv-i2c.c !CONFIG_I2C/!CONFIG_I2C_MODULE: add NULL, no adapter to delete; osapi.c RmI2cRemoveGpuPorts deletes only live non-NULL add result; no transfer, device or false cleanup grant",
     "nv_i2c_add_adapter nv_i2c_del_adapter"),
    ("optional-feature-contract", "tdisp-platform-service-admission",
     "nv.c: nv_detect_conf_compute_platform only enables the TSM guest mechanism on active-CC AARCH64 with CONFIG_TSM_GUEST; os-interface.c protected-map unavailable branch. Native x86 has no service; exact measured ordinary CC admission required before raw Boolean consumption, unknown/active blocked, no TDI or mapping authority",
     "os_tdisp_enabled os_is_tdisp_tdi_run_state os_map_device_paddr_range_protected"),
    ("optional-feature-contract", "virtualization-build-capability",
     "os-interface.c: independent non-VGPU_KVM, non-VGX, non-GRID and non-DEVICE_VM build branches explicitly report unsupported/absent; do not infer this from CPU vendor",
     "os_call_vgpu_vfio os_inject_vgx_msi os_is_grid_supported os_get_grid_csp_support os_device_vm_present"),
    ("optional-feature-contract", "architecture-and-power-feature",
     "nv.c: device memory configuration AARCH64-only; idle/not-idle return NV_ERR_NOT_SUPPORTED when runtime PM absent; os-interface.c: Tegra boost needs devfreq service",
     "nv_get_device_memory_config nv_indicate_idle nv_indicate_not_idle os_tegra_igpu_perf_boost"),
    ("optional-feature-contract", "accounting-subsystem-gate",
     "os-interface.c: OS_CGROUP_IMPL_NONE when no supported controller; memacct.c: memacctOneTimeSetup/InitGpuInfo gates absence; no fabricated cgroup, charge, or resource grant",
     "os_cgroup_implementation os_cgroup_for_pid os_cgroup_get os_cgroup_get_from_fd os_cgroup_parent os_cgroup_put os_dmem_cgroup_state_evict_valuable os_dmem_cgroup_try_charge os_dmem_cgroup_uncharge"),
    ("optional-feature-contract", "dma-buf-feature-gate",
     "os-interface.c: os_dma_buf_enabled has an actual build-config absent state; never implies that any real DMA import or mapping succeeded",
     "os_dma_buf_enabled"),
    ("optional-feature-service", "imex-channel-namespace",
     "os.c: osImexChannelIsSupported/Count/Get; nv-caps-imex.c: actual channel namespace and typed descriptor; absence requires native service evidence, never a fake channel",
     "os_imex_channel_is_supported os_imex_channel_count os_imex_channel_get"),
    ("device-ownership-and-runtime", "gpu-timer-and-interrupt",
     "nv-nano-timer.c -> rm_run_nano_timer_callback requires a real GPU; UVM and SoC IRQ callbacks need owned routes, not no-op completions",
     "nv_cancel_nano_timer nv_create_nano_timer nv_destroy_nano_timer nv_start_nano_timer nv_schedule_uvm_drain_p2p nv_schedule_uvm_isr nv_schedule_uvm_resume_p2p nv_control_soc_irqs"),
    ("device-ownership-and-runtime", "dma-domain-and-peer-mappings",
     "nv-dma.c/nv-dmabuf.c: actual domain, IOVA, scatter-gather, peer and import ownership with matched unmap/release; no addresses published before domain authorization",
     "nv_dma_cache_invalidate nv_dma_import_dma_buf nv_dma_import_from_fd nv_dma_import_sgt nv_dma_is_map_resource_usable nv_dma_map_mmio nv_dma_map_peer nv_dma_release_dma_buf nv_dma_release_sgt nv_dma_unmap_mmio nv_dma_unmap_peer nv_register_peer_io_mem nv_unregister_peer_io_mem os_iommu_sva_bind os_iommu_sva_unbind"),
    ("device-ownership-and-runtime", "host-frames-and-user-mappings",
     "nv page registration, PMA/ATS NUMA and file VA mappings require real page pin/compound/range ownership, current process mapping and completed DMA release",
     "nv_alias_pages nv_alloc_user_mapping nv_free_user_mapping nv_register_phys_pages nv_register_sgt nv_register_user_pages nv_unregister_phys_pages nv_unregister_sgt nv_unregister_user_pages os_alloc_pages_node os_count_tail_pages os_get_page os_get_page_refcount os_put_page os_unlock_user_pages os_numa_memblock_size os_offline_page_at_address"),
    ("device-ownership-and-runtime", "cache-and-memory-accounting",
     "os-interface.c: real cache and NUMA operations; kern_mem_sys_ctrl.c: reclaimable memory query; no guessed topology or whole-machine cache effects for unowned pages",
     "os_flush_cpu_cache_all os_flush_user_cache os_get_numa_node_memory_usage os_get_reclaimable_memory_usage"),
    ("device-ownership-and-runtime", "gpu-power-reset-and-soc-resource",
     "nv.c/os-interface.c: real audio dynamic PM and BIF reset capability; os.c: syncpoint aperture query is a real platform resource, not an arbitrary physical range",
     "nv_audio_dynamic_power os_is_bif_reset_supported nv_get_syncpoint_aperture"),
)


def startup_boundary(name):
    for boundary, phase, source, names in REVIEWED_BOUNDARIES:
        if name in names.split():
            return {"startup_boundary": boundary, "startup_phase": phase,
                    "source_boundary": source}
    return {"startup_boundary": "needs-callsite-review", "startup_phase": "unclassified",
            "source_boundary": "No reviewed call-site contract; not evidence that an import is optional"}


def annotate_raw_link(raw_link, kernel):
    if "unresolved" not in raw_link:
        return
    unresolved = {x["symbol"] for x in raw_link["unresolved"]}
    raw_link["resolved_by_kernel_exports"] = sorted(unresolved & kernel)
    missing = sorted(unresolved - kernel)
    gates = [name for name in missing if startup_boundary(name)["startup_boundary"] ==
             "future-native-integration-gate"]
    raw_link["actual_missing_after_kernel_export_table"] = [
        {"symbol": name, "class": classify(name), "milestone": priority(name),
         **startup_boundary(name)} for name in missing]
    raw_link["actual_missing_by_milestone"] = dict(sorted(Counter(priority(name) for name in missing).items()))
    raw_link["actual_missing_by_startup_boundary"] = dict(sorted(Counter(
        startup_boundary(name)["startup_boundary"] for name in missing).items()))
    raw_link["explicit_future_integration_gates"] = gates
    raw_link["actual_missing_vendor_or_native_abi_count"] = len(missing) - len(gates)
    raw_link["startup_boundary_limitations"] = [
        "Reviewed semantic boundary is not dynamic reachability or evidence that the OS feature is absent.",
        "Optional-feature-contract means the pinned source provides a conditional absent/unsupported contract, not that adding a callback stub is correct.",
        "An explicit future integration gate is a required native ownership/readiness predicate, not a vendor import; excluded from the vendor-or-native-ABI count, never from the actual unresolved list.",
        "No symbol classification changes link inputs, code generation, signature verification or load authorization."]
    raw_link["actual_external_linux_thunks"] = sorted(
        name for name in missing if name.startswith(("__x86_indirect_thunk_", "__x86_return_thunk")))


def select_raw(vendor_units, raw, providers, source_dir, native_init_manifest=None,
               gpu_lock_manifest=None, rmapi_cache_manifest=None, rmapi_lock_manifest=None,
               osinit_registry_manifest=None, server_boot_manifest=None, oplog_boot_manifest=None,
               system_export_manifest=None, rm_locks_manifest=None, sys_child_manifest=None,
               gpumgr_child_manifest=None, fabric_child_manifest=None):
    raw_by_name = {p.name: p for p in raw}
    raw_names = set(raw_by_name)
    provenance = native_init_provenance(native_init_manifest, source_dir, raw_by_name)
    provenance.update(gpu_lock_provenance(gpu_lock_manifest, source_dir, raw_by_name))
    provenance.update(rm_locks_provenance(rm_locks_manifest, source_dir, raw_by_name))
    if "rm-locks-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "locks_common.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "locks_common.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("rmLocksAlloc", "rmLocksFree", "rmLocksAcquireAll", "rmLocksReleaseAll",
                         "workItemLocksAcquire", "workItemLocksRelease")) or
                "neko_nv_rm_locks_native_owned" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned RM locks wrapper unit")
    provenance.update(rmapi_cache_provenance(rmapi_cache_manifest, source_dir, raw_by_name))
    provenance.update(rmapi_lock_provenance(rmapi_lock_manifest, source_dir, raw_by_name))
    provenance.update(osinit_registry_provenance(osinit_registry_manifest, source_dir, raw_by_name))
    provenance.update(server_boot_provenance(server_boot_manifest, source_dir, raw_by_name))
    provenance.update(oplog_boot_provenance(oplog_boot_manifest, source_dir, raw_by_name))
    provenance.update(system_export_provenance(system_export_manifest, source_dir, raw_by_name))
    provenance.update(sys_child_provenance(sys_child_manifest, source_dir, raw_by_name))
    provenance.update(gpumgr_child_provenance(gpumgr_child_manifest, source_dir, raw_by_name))
    provenance.update(fabric_child_provenance(fabric_child_manifest, source_dir, raw_by_name))
    if "g-fabric-native.o" in raw_names:
        for name, (_, original, _, cls) in FABRIC_CHILD_UNITS.items():
            originals = [p for p in vendor_units if p.name == name]
            required = set(COMPILED_REPLACEMENTS[name][2]) - {"neko_nv_fabric_child_storage_is"}
            if (len(originals) != 1 or not source_identity(originals[0], Path(original).name) or
                    not all(nm(originals[0]).get(n) == "T" for n in required) or
                    (cls and not all(nm(originals[0]).get(n) == "R" for n in sys_child_class_metadata(cls))) or
                    {"neko_nv_fabric_child_object_fault", "neko_nv_fabric_child_lock_fault"} & set(nm(originals[0], undefined=True))):
                raise RuntimeError(f"expected exactly one actual original pinned Fabric source: {name}")
    if "g-gpumgr-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "g_gpu_mgr_nvoc.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "g_gpu_mgr_nvoc.c") or
                not all(nm(originals[0]).get(n) == "T" for n in COMPILED_REPLACEMENTS["g_gpu_mgr_nvoc.o"][2]) or
                not all(nm(originals[0]).get(n) == "R" for n in sys_child_class_metadata("OBJGPUMGR")) or
                "neko_nv_gpumgr_child_alloc_fault" in nm(originals[0], undefined=True)):
            raise RuntimeError("expected exactly one actual original pinned generated GPU manager unit")
        for name, (filename, exports, classes) in GPUMGR_ORIGINAL_UNITS.items():
            originals = [p for p in vendor_units if p.name == name]
            if (name in raw_names or len(originals) != 1 or not source_identity(originals[0], filename) or
                    not all(nm(originals[0]).get(n) == "T" for n in exports) or
                    not all(nm(originals[0]).get(n) == "R" for cls in classes for n in sys_child_class_metadata(cls))):
                raise RuntimeError(f"actual original GPU manager/architecture provider missing or replaced: {name}")
    if "g-platform-native.o" in raw_names:
        for name, (_, original, _, cls) in SYS_CHILD_UNITS.items():
            originals = [p for p in vendor_units if p.name == name]
            if (len(originals) != 1 or not source_identity(originals[0], Path(original).name) or
                    not all(nm(originals[0]).get(n) == "T" for n in COMPILED_REPLACEMENTS[name][2]) or
                    (cls and not all(nm(originals[0]).get(n) == "R" for n in sys_child_class_metadata(cls))) or
                    {"neko_nv_sys_child_alloc_fault", "neko_nv_sys_child_mutex_fault"} & set(nm(originals[0], undefined=True))):
                raise RuntimeError(f"expected exactly one actual original pinned NVOC child source: {name}")
    if "system-export-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "system.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "system.c") or
                nm(originals[0]).get("g_pSys") != "B" or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("coreInitializeRm", "coreShutdownRm", "RmInitRm", "RmDestroyRm",
                         "sysConstruct_IMPL", "sysDestruct_IMPL")) or
                "neko_nv_sys_export_cache_fixture_init" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned system.c unit")
    if "port-core-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "core.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "core.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("portInitialize", "portShutdown", "portIsInitialized")) or
                "neko_nv_port_native_refs" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned NVPort core.c unit")
    if "oplog-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "op_event_log.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "op_event_log.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("opEventLogConstruct", "opEventLogDestruct", "opEventLogAppend", "opevtlogRegisterBind")) or
                "neko_nv_oplog_native_idle" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original operational-event-log unit")
    if "rs-server-native.o" in raw_names:
        for name, source, exports, private in (
            ("rs_server.o", "rs_server.c", ("serverConstruct", "serverDestruct", "serverAllocClient",
                                            "serverFreeResourceTree"), "neko_nv_server_storage_cold"),
            ("sharing.o", "sharing.c", ("serverInitGlobalSharePolicies",
                                        "serverShareResourceLookupLockFlags"), "neko_nv_server_alloc_fault"),
        ):
            originals = [p for p in vendor_units if p.name == name]
            if (len(originals) != 1 or not source_identity(originals[0], source) or
                    not all(nm(originals[0]).get(n) == "T" for n in exports) or
                    private in set(nm(originals[0])) | set(nm(originals[0], undefined=True))):
                raise RuntimeError(f"expected exactly one original pinned server storage unit: {name}")
    if "osinit-registry-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "osinit.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "osinit.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("osRmInitRm", "RmShutdownRm", "osAttachGpu")) or
                "RmInitRegistry" not in nm(originals[0], undefined=True)):
            raise RuntimeError("expected exactly one actual original pinned osinit.c unit")
    if "rmapi-lock-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "rmapi.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "rmapi.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("rmapiInitialize", "rmapiShutdown", "rmapiLockIsOwner")) or
                "neko_nv_rmapi_lock_native_idle" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned rmapi.c unit")
    if "rmapi-cache-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "rmapi_cache.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "rmapi_cache.c") or
                not all(nm(originals[0]).get(n) == "T" for n in
                        ("rmapiControlCacheInit", "rmapiControlCacheFree", "rmapiControlCacheGetMode")) or
                "neko_nv_rmapi_cache_native_idle" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned rmapi_cache.c unit")
    if "registry-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "registry.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "registry.c") or
                not all(nm(originals[0]).get(n) == "T" for n in ("RmInitRegistry", "RmDestroyRegistry")) or
                "neko_nv_registry_native_idle" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned registry.c native compilation unit")
    if "gpu-lock-native.o" in raw_names:
        originals = [p for p in vendor_units if p.name == "locks.o"]
        if (len(originals) != 1 or not source_identity(originals[0], "locks.c") or
                not all(nm(originals[0]).get(n) == "T" for n in ("rmGpuLockInfoInit", "rmGpuLockInfoDestroy")) or
                "neko_nv_gpu_lock_native_idle" in nm(originals[0])):
            raise RuntimeError("expected exactly one actual original pinned locks.c native compilation unit")
    selected, replacements = [], []
    release_only = []
    # Full native closure uses the ordinary upstream assertion implementation
    # and actual journal.c. Early hook remapping applies to the shipping probe
    # only, with a distinct hook name, no assertion suppression.
    early = raw_by_name.get("nvassert-early.o")
    if early is not None:
        if (not source_identity(early, "nvassert.c") or
                "neko_nv_early_rcdb_assert" not in nm(early, undefined=True)):
            raise RuntimeError("unverified early assertion alternative")
        release_only.append({"release_object": early.name, "full_native_vendor_unit": "nvassert.o",
                             "reason": "full native audit uses actual vendor RCDB journal; shipping early hook is pre-OBJSYS only"})
    # Signed user pin diagnostics call the same actual CPU-only wrapper
    # implementation under private names. Use its separately compiled
    # exact vendor ABI raw provider, not both definitions or a fake grant.
    user_diag = raw_by_name.get("user-pages-diag.o")
    if user_diag is not None or "user_pages_os.o" in raw_by_name:
        user_raw = raw_by_name.get("user_pages_os.o")
        names = {"os_lock_user_pages", "os_unlock_user_pages"}
        aliases = {"neko_nv_fixture_lock_user_pages", "neko_nv_fixture_unlock_user_pages"}
        fixture = {"neko_nv_user_pages_fixture"}
        if (not user_diag or not user_raw or
                not source_identity(user_diag, "user_pages_os.c") or
                not source_identity(user_raw, "user_pages_os.c") or
                not all(nm(user_diag).get(n) == "T" for n in aliases | fixture) or
                names & set(nm(user_diag)) or
                not all(nm(user_raw).get(n) == "T" for n in names | fixture) or
                aliases & set(nm(user_raw))):
            raise RuntimeError("unverified CPU-only raw user pin provider or diagnostic alias")
        release_only.append({"release_object": user_diag.name,
            "full_native_provider": user_raw.name,
            "reason": "same actual CPU-only source, private diagnostic names in shipping; exact vendor ABI raw-only, no RM registration or DMA"})
    # Unlike the shared-named CPU pin diagnostic, TDISP has *all* symbols
    # privately renamed. Keep both distinct genuine objects in the raw link:
    # the staged driver's own symbols may reference the private diagnostics,
    # while real vendor units reference the actual raw ABI. No exclusion or
    # duplicate-definition suppression is needed.
    tdisp_diag, tdisp_raw = raw_by_name.get("tdisp-platform-diag.o"), raw_by_name.get("tdisp_platform.o")
    if tdisp_diag is not None or tdisp_raw is not None:
        if (not tdisp_diag or not tdisp_raw or
                not source_identity(tdisp_diag, "tdisp_platform.c") or
                not source_identity(tdisp_raw, "tdisp_platform.c") or
                not tdisp_alias_contract(nm(tdisp_raw), nm(tdisp_diag))):
            raise RuntimeError("unverified raw TDISP service contract or private diagnostic aliases")
    for p in vendor_units:
        compiled = COMPILED_REPLACEMENTS.get(p.name)
        if compiled and compiled[0] in raw_names:
            alternative, filename, symbols = compiled
            obj = raw_by_name[alternative]
            defs = nm(obj)
            if not source_identity(obj, filename) or not all(defs.get(name) == "T" for name in symbols):
                raise RuntimeError(f"unverified selected native provider {alternative}")
            row = {"vendor_unit": p.name, "replacement_object": alternative,
                   "original_compiled_source": filename, "exact_exported_entry_names": list(symbols)}
            if alternative in provenance:
                row["version_pinned_native_derivative"] = provenance[alternative]
                row["original_compiled_source"] = Path(provenance[alternative]["original"]).name
                row["replacement_compiled_source"] = filename
            replacements.append(row)
            continue

        replacement = SOURCE_REPLACEMENTS.get(p.name)
        if replacement:
            source, include, object_name = replacement
            text = (source_dir / source).read_text()
            exact = re.search(r'^\s*#\s*include\s*"' + re.escape(include) + r'"\s*$', text, re.M)
            if exact and object_name in raw_names:
                replacements.append({"vendor_unit": p.name, "replacement_object": object_name,
                                     "adapter_source": source, "included_pinned_source": include})
                continue
        selected.append(p)
    # Do not feed the separately prelinked C closures into the raw link;
    # vendor units + raw adapter C objects supply their actual constituents.
    selected += [p for p in raw if p.name not in {"nvassert-early.o", "user-pages-diag.o"}] + [p for p in providers if p.name not in {"nvidia.rm.o", "nvidia.port.o"}]
    unique, aliases = unique_exact_inputs(selected)
    return unique, replacements, aliases, release_only


def test():
    report = describe({"dup": "T", "weak": "W"},
                      {"os_map": "U", "libspdm_crypto": "U", "memcpy": "U",
                       "__x86_indirect_thunk_rax": "U", "os_unused": "U"},
                      {"adapter.o": {"os_map": "T", "dup": "T", "weak": "T", "os_unused": "T"}},
                      {"os_map": "T", "dup": "T", "weak": "T"},
                      {"os_map": "T", "dup": "T", "weak": "T"},
                      {"memcpy"}, {"before-gc.o": {"os_unused": "T"}})
    assert set(report["resolved_by_native_module"]) == {"os_map"}
    assert report["resolved_by_kernel_export_table"] == ["memcpy"]
    assert report["missing_counts_by_class"] == {
        "compiler-runtime": 1, "external-vendor-library": 1, "os-adapter-abi": 1}
    assert report["unimplemented_counts_by_class"] == {
        "compiler-runtime": 1, "external-vendor-library": 1}
    assert set(report["present_before_gc_not_retained_export"]) == {"os_unused"}
    assert set(x["symbol"] for x in report["no_native_provider_found"]) == {
        "libspdm_crypto", "__x86_indirect_thunk_rax"}
    assert report["external_linux_thunks"] == ["__x86_indirect_thunk_rax"]
    assert [x["link_risk"] for x in report["vendor_module_definition_overlaps"]] == [
        "strong-duplicate-candidate", "weak-or-common-overlap"]
    assert classify("__nvoc_class_def_OBJSYS") == "vendor-internal"
    assert classify("nvlink_malloc") == "os-adapter-abi"
    assert classify("_ZN4neko4heap5allocEm") == "kernel-runtime"
    reviewed = [name for _, _, _, names in REVIEWED_BOUNDARIES for name in names.split()]
    assert len(reviewed) == len(set(reviewed))
    assert startup_boundary("nv_acpi_is_battery_present")["startup_phase"] == "early-static-config"
    assert startup_boundary("os_get_grid_csp_support")["startup_boundary"] == "optional-feature-contract"
    assert startup_boundary("nv_match_gpu_os_info")["startup_phase"] == "typed-process-resource-lifetime"
    assert startup_boundary("nv_dma_map_mmio")["startup_boundary"] == "device-ownership-and-runtime"
    assert startup_boundary("unreviewed_new_import")["startup_boundary"] == "needs-callsite-review"
    assert len(DEVICE_ROOTS) == len(set(DEVICE_ROOTS))
    assert {"rm_init_private_state", "rm_init_adapter", "rm_shutdown_adapter", "rm_isr",
            "rm_isr_bh", "rm_isr_bh_unlocked", "rm_ioctl", "rm_cleanup_file_private"} <= set(DEVICE_ROOTS)
    assert not set(DEVICE_ROOTS) & (set(ROOTS) | set(DRIVER_ROOTS))
    assert tdisp_alias_contract(dict(TDISP_RAW_DEFS), dict(TDISP_PRIVATE_DEFS))
    assert not tdisp_alias_contract(dict(TDISP_RAW_DEFS), {**TDISP_PRIVATE_DEFS, "os_tdisp_enabled": "D"})
    assert not tdisp_alias_contract({**TDISP_RAW_DEFS, "os_tdisp_enabled": "B"}, dict(TDISP_PRIVATE_DEFS))
    link = {"unresolved": [{"symbol": "os_queue_work_item"},
                           {"symbol": "neko_nv_full_rm_work_ready"},
                           {"symbol": RMAPI_STARTUP_GATE}, {"symbol": "memcpy"}]}
    annotate_raw_link(link, {"memcpy"})
    assert len(link["actual_missing_after_kernel_export_table"]) == 3
    assert link["actual_missing_vendor_or_native_abi_count"] == 1
    assert link["explicit_future_integration_gates"] == sorted([RMAPI_STARTUP_GATE,
                                                               "neko_nv_full_rm_work_ready"])
    print("native audit classification/provider tests passed")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--ld")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--vendor", type=Path)
    ap.add_argument("--prelink", type=Path)
    ap.add_argument("--final", type=Path)
    ap.add_argument("--kernel-ld", type=Path)
    ap.add_argument("--raw-provider", type=Path, action="append", default=[])
    ap.add_argument("--raw-only-provider", type=Path, action="append", default=[],
                    help="real adapter object built exclusively for the non-shippable raw closure")
    ap.add_argument("--raw-extra-root", action="append", default=[],
                    help="root of the separately measured expanded native runtime link")
    ap.add_argument("--device-path-audit", action="store_true",
                    help="measure additional actual pinned device/IRQ/client roots without affecting startup or release scope")
    ap.add_argument("--vendor-manifest", type=Path)
    ap.add_argument("--source-dir", type=Path)
    ap.add_argument("--native-init-manifest", type=Path)
    ap.add_argument("--gpu-lock-manifest", type=Path)
    ap.add_argument("--rm-locks-manifest", type=Path)
    ap.add_argument("--rmapi-cache-manifest", type=Path)
    ap.add_argument("--rmapi-lock-manifest", type=Path)
    ap.add_argument("--osinit-registry-manifest", type=Path)
    ap.add_argument("--server-boot-manifest", type=Path)
    ap.add_argument("--oplog-boot-manifest", type=Path)
    ap.add_argument("--system-export-manifest", type=Path)
    ap.add_argument("--sys-child-manifest", type=Path)
    ap.add_argument("--gpumgr-child-manifest", type=Path)
    ap.add_argument("--fabric-child-manifest", type=Path)
    ap.add_argument("providers", type=Path, nargs="*")
    a = ap.parse_args()
    if a.self_test:
        test()
        return
    if not all((a.ld, a.out, a.vendor, a.prelink, a.final, a.kernel_ld, a.providers)):
        ap.error("audit requires linker, output, vendor closure, real prelink/final links, kernel exports and object providers")
    if (a.raw_only_provider or a.raw_extra_root or a.device_path_audit) and not (a.vendor_manifest and a.source_dir):
        ap.error("raw-only runtime providers/roots require the real vendor unit manifest and source identity")
    if a.raw_extra_root and not a.raw_only_provider:
        ap.error("extra runtime roots require real raw-only provider objects")
    a.out.mkdir(parents=True, exist_ok=True)
    providers, aliases = unique_exact_inputs(a.providers)
    raw_only, raw_only_aliases = unique_exact_inputs(a.raw_only_provider)
    shipping_paths = {p.resolve() for p in providers + a.raw_provider}
    if any(p.resolve() in shipping_paths for p in raw_only):
        raise RuntimeError("raw-only provider also listed as shipping or pre-GC release input")
    raw_only_defs = {name for p in raw_only for name in nm(p)}
    if not set(a.raw_extra_root) <= raw_only_defs:
        raise RuntimeError("raw runtime roots must be real defined names in raw-only provider artifacts")
    vendor_defined = nm(a.vendor)
    imports = nm(a.vendor, undefined=True)
    if any(name not in vendor_defined for name in ROOTS):
        raise RuntimeError("actual RM initialization/shutdown roots absent from native closure")
    prelink = nm(a.prelink)
    final = nm(a.final)
    kernel = set(re.findall(r"^PROVIDE\(([^\s=]+)\s*=", a.kernel_ld.read_text(), re.M))
    if not kernel:
        raise RuntimeError("kernel export table empty or unrecognized")
    report = describe(vendor_defined, imports, {p.name: nm(p) for p in providers}, prelink, final, kernel,
                      {p.name: nm(p) for p in a.raw_provider})
    # Conditional native absence contracts are *not* functional method
    # implementations. Record only actual retained exported symbols and the
    # exact permitted configuration separately from raw missing counts.
    acpi_contract = {"nv_acpi_is_battery_present", "nv_acpi_ddc_method", "nv_acpi_dod_method",
                     "nv_acpi_dsm_method", "nv_acpi_mux_method", "nv_acpi_rom_method"}
    retained_acpi = sorted(acpi_contract & set(prelink) & set(final))
    report["conditional_native_profiles"] = [{
        "profile": "native-no-acpi-namespace-service",
        "retained_export_names": retained_acpi,
        "required_profile_exports_complete": set(retained_acpi) == acpi_contract,
        "namespace_method_service": "unsupported in native table-only OS; no AML evaluation",
        "physical_rechargeable_slot": "unknown; availability Boolean is not physical absence",
        "vendor_contract": "kernel-open/nvidia/nv-acpi.c no-NV_LINUX_ACPI_EVENTS_SUPPORTED branch; status functions return NV_ERR_NOT_SUPPORTED with output fields unchanged",
        "private_vendor_static_config_preflight_retained": all(name in prelink and name in final for name in
            ("neko_nv_acpi_static_config_check", "osInitSystemStaticConfig")),
        "limitation": "retained symbol presence does not prove the no-service profile or successful runtime preflight; diagnostics require native measured service and known platform/CC facts"}]
    optional_contract = {"os_cgroup_implementation", "os_cgroup_for_pid", "os_cgroup_get_from_fd",
                         "os_cgroup_parent", "os_dmem_cgroup_state_evict_valuable", "os_is_grid_supported",
                         "os_get_grid_csp_support", "os_call_vgpu_vfio", "os_device_vm_present", "os_inject_vgx_msi",
                         "os_dma_buf_enabled", "os_imex_channel_is_supported", "os_imex_channel_count", "os_imex_channel_get"}
    retained_optional = sorted(optional_contract & set(prelink) & set(final))
    report["conditional_native_profiles"].append({
        "profile": "native-desktop-optional-services-absent",
        "retained_export_names": retained_optional,
        "required_profile_exports_complete": set(retained_optional) == optional_contract,
        "vendor_contract": "kernel-open/nvidia/os-interface.c conditional absent-controller and non-GRID/non-VGPU/non-Device-VM branches; DMA-BUF feature flag and IMEX typed service availability",
        "availability": "native cgroup, GRID/CSP/vGPU/Device-VM, DMA-BUF and IMEX services absent; no resource, account, authorization, IRQ or DMA operation completed",
        "limitation": "conditional availability ABI only; actual dmem charge/uncharge, cgroup reference lifetime and real DMA/IMEX authorization still require ownership and service implementation; staged diagnostics do not initialize OBJSYS or memacct"})
    cache_contract = {"os_flush_cpu_cache_all", "os_flush_user_cache"}
    retained_cache = sorted(cache_contract & set(prelink) & set(final))
    report["conditional_native_profiles"].append({
        "profile": "native-x86-whole-cache-unsupported",
        "retained_export_names": retained_cache,
        "required_profile_exports_complete": set(retained_cache) == cache_contract,
        "vendor_contract": "kernel-open/nvidia/os-interface.c non-AARCH64 status branch returns NV_ERR_NOT_SUPPORTED",
        "availability": "exact unsupported status, no whole-cache execution; no I/O coherence or DMA grant claimed",
        "limitation": "nv_dma_cache_invalidate is a distinct void ABI and remains unresolved until real mapping, cache and domain ownership; not a successful no-op or a replacement with WC SFENCE"})
    # This profile is independently labelled as absence of a native service,
    # not a functioning protected mapper or an enabled device. Verify that the
    # release can only consume its private diagnostic namespace. The real ABI
    # object is independently built and fed only into the non-shippable link.
    tdisp_diag = next((p for p in a.raw_provider if p.name == "tdisp-platform-diag.o"), None)
    tdisp_raw = next((p for p in raw_only if p.name == "tdisp_platform.o"), None)
    if tdisp_diag is not None or tdisp_raw is not None:
        if (not tdisp_diag or not tdisp_raw or not tdisp_alias_contract(nm(tdisp_raw), nm(tdisp_diag)) or
                not source_identity(tdisp_diag, "tdisp_platform.c") or not source_identity(tdisp_raw, "tdisp_platform.c") or
                set(TDISP_RAW_DEFS) & (set(prelink) | set(final)) or
                not set(TDISP_PRIVATE_DEFS) <= (set(prelink) & set(final))):
            raise RuntimeError("raw TDISP ABI leaked into release or exact private fixture/provider pair is missing")
        report["conditional_native_profiles"].append({
            "profile": "native-x86-measured-ordinary-tdisp-service-unavailable",
            "raw_provider_artifact": tdisp_raw.name,
            "raw_exact_pre_gc_symbols": sorted(TDISP_RAW_DEFS),
            "signed_private_fixture_artifact": tdisp_diag.name,
            "signed_private_alias_exports": sorted(TDISP_PRIVATE_DEFS),
            "signed_raw_vendor_exports": [],
            "vendor_contract": "nv.c AARCH64 active CC CONFIG_TSM_GUEST platform decision; os-interface.c unavailable protected-map contract",
            "availability": "measured ordinary x86 profile lacks the TSM/TDISP protected mapping service; unknown/active CC remains blocked; actual device TDI state not established",
            "future_raw_loader_gate": "actual neko_nv_tdisp_platform_start and neko_nv_tdisp_platform_ready required before any raw direct Boolean consumer; neither invoked by signed probe",
            "limitation": "raw-only exact ABI presence and private diagnostic do not initialize OBJSYS, create a TDI, map registers, grant a device or DMA, or prove actual full RM readiness"})
    cap_hooks = ("os_nv_cap_validate_and_dup_fd", "os_nv_cap_close_fd", "nv_acquire_fabric_mgmt_cap")
    report["native_foundations"] = [{
        "facility": "kernel-typed-capability-file-reference",
        "kernel_fixture_exported": "_ZN4neko10capability13fixture_checkEPNS_3vfs4FileES3_" in kernel,
        "vendor_capability_hooks_retained": {name: name in prelink and name in final for name in cap_hooks},
        "limitation": "private native authority/object identity and revocable typed VFS File references only; no GPU/Fabric issuance, UID policy, process fd slot lease/owner generation or exact vendor FD dup/close semantics; metadata grants no rights"}]
    report["native_foundations"].append({
        "facility": "kernel-current-process-private-user-page-pin-lease",
        "integration_diagnostic_exports": {name: name in kernel for name in
            ("_ZN4neko8user_pin24diagnostic_begin_currentEm", "_ZN4neko8user_pin15diagnostic_stepEm")},
        "native_cpu_lease_exports": {name: name in kernel for name in
            ("_ZN4neko8user_pin15acquire_currentEPKvmjNS0_6AccessERNS0_5LeaseE",
             "_ZN4neko8user_pin15inspect_currentEPKvNS0_5LeaseERNS0_4InfoE",
             "_ZN4neko8user_pin7releaseEPKvRNS0_5LeaseEPNS0_11ReleaseInfoE")},
        "exact_vendor_cpu_pin_provider_raw_only": ("user_pages_os.o" in {p.name for p in raw_only}),
        "limitation": "actual native private realized user-page ownership and retained CPU-only backing lease; signed no-GPU integration diagnostic uses private aliases, exact vendor pin/unpin raw only, no NVIDIA RM registration/import authorization, DMA mapping, foreign process or arbitrary physical address"})
    # This is one new kernel-resolved import, not an RM ABI implementation.
    ram_fixture = "_ZN4neko4proc20per_open_ram_fixtureEm"
    dispatch_units = [p for p in providers if p.name == "nvidia.o"]
    ram_fixture_report = None
    if dispatch_units:
        if (len(dispatch_units) != 1 or ram_fixture not in nm(dispatch_units[0], undefined=True) or
                ram_fixture not in nm(a.prelink, undefined=True) or ram_fixture not in kernel or
                final.get(ram_fixture) != "A"):
            raise RuntimeError("actual signed ordinary per-open RAM fixture kernel import missing or unresolved")
        ram_fixture_report = {
            "facility": "kernel-opt-in-per-open-ordinary-shared-ram-view",
            "integration_only_fixture_import": ram_fixture,
            "kernel_export_table_resolved": True,
            "raw_closure_kernel_resolved_scopes": [],
            "limitation": "native test of exact ordinary own memfd-backed anonymous per-open Files, paired retained CPU mapping owners and strict retirement; no general mapping syscall, NVIDIA named control mapping callback, raw PFN or device/DMA/client/authority grant; symbol presence alone is not runtime proof"}
        report["native_foundations"].append(ram_fixture_report)
    # The actual kernel-owned invocation query is a native module import;
    # retaining it does not resolve the future full-RM startup owner gate.
    load_receipt = "_ZN4neko7drivers18current_load_epochEPFlvE"
    load_receipt_report = None
    if dispatch_units:
        if (len(dispatch_units) != 1 or nm(dispatch_units[0], undefined=True).get(load_receipt) != "U" or
                nm(a.prelink, undefined=True).get(load_receipt) != "U" or load_receipt in prelink or
                load_receipt not in kernel or final.get(load_receipt) != "A"):
            raise RuntimeError("actual signed NVIDIA load invocation query missing or unresolved")
        load_receipt_report = {
            "facility": "kernel-authenticated-nvidia-load-invocation-receipt",
            "exact_native_query_import": load_receipt,
            "kernel_export_table_resolved": True,
            "raw_closure_kernel_resolved_scopes": [],
            "limitation": "authenticated synchronous load entry and exact current native initializer identity only; kernel query neither admits SYS, asynchronous producers, clients, devices or DMA, nor resolves the future full-RM startup-exclusive gate; symbol presence alone is not runtime proof"}
        report["native_foundations"].append(load_receipt_report)
    # The committed query is distinct from the active initializer receipt.
    # Both are actual kernel imports; neither supplies the future SYS gate.
    publication_receipt = "_ZN4neko7drivers20published_load_epochEPFlvE"
    publication_receipt_report = None
    if dispatch_units:
        if (len(dispatch_units) != 1 or nm(dispatch_units[0], undefined=True).get(publication_receipt) != "U" or
                nm(a.prelink, undefined=True).get(publication_receipt) != "U" or publication_receipt in prelink or
                publication_receipt not in kernel or final.get(publication_receipt) != "A"):
            raise RuntimeError("actual signed NVIDIA committed publication query missing or unresolved")
        publication_receipt_report = {
            "facility": "kernel-committed-nvidia-named-control-publication-receipt",
            "exact_native_query_import": publication_receipt,
            "kernel_export_table_resolved": True,
            "raw_closure_kernel_resolved_scopes": [],
            "limitation": "actual committed authenticated load identity for named version-only File admission, separate from the active initializer; not a caller privilege, a revocable operation or unload lease, full SYS startup-exclusive owner, real RM client, GPU or DMA grant; symbol presence alone is not runtime proof"}
        report["native_foundations"].append(publication_receipt_report)
    # Exact actual CPU-worker receipt imports. The existing ordinary
    # scheduler APIs remain available to other kernel code; these native
    # worker objects no longer rely on a naked TID or list polling to join.
    worker_imports = {
        "spawn": "_ZN4neko5sched14spawn_joinableEPKcPFvmEmRNS0_10WorkerJoinENS0_8PriorityE",
        "owned": "_ZN4neko5sched12worker_ownedERKNS0_10WorkerJoinE",
        "is_current": "_ZN4neko5sched17worker_is_currentERKNS0_10WorkerJoinE",
        "diagnostic_id": "_ZN4neko5sched20worker_diagnostic_idERKNS0_10WorkerJoinE",
        "try_join": "_ZN4neko5sched8try_joinERNS0_10WorkerJoinE",
    }
    worker_all = set(worker_imports.values())
    worker_basic = worker_all - {worker_imports["diagnostic_id"]}
    worker_obsolete = {
        "_ZN4neko5sched5spawnEPKcPFvmEmNS0_8PriorityE",
        "_ZN4neko5sched15for_each_threadEPNS_4proc7ProcessEPFvPNS0_6ThreadEPvES6_",
    }
    worker_signed_units = {
        "nvidia.os.o": worker_basic,
        "nvidia.platform_os.o": worker_basic - {worker_imports["is_current"]},
        "nvidia.rm_timer_os.o": worker_all,
    }
    worker_raw_unit = "nvidia.rm_work_os.o"
    worker_receipt_report = None
    if any(p.name in worker_signed_units for p in providers) or any(p.name == worker_raw_unit for p in raw_only):
        def worker_unit_imports(paths, name, expected):
            units = [p for p in paths if p.name == name]
            if len(units) != 1:
                raise RuntimeError("actual native worker source object missing or duplicated: " + name)
            undefined = nm(units[0], undefined=True)
            if (set(undefined) & worker_all != expected or
                    not all(undefined.get(n) == "U" for n in expected) or
                    worker_obsolete & set(undefined)):
                raise RuntimeError("actual worker receipt imports incomplete or old numeric join retained: " + name)
            return sorted(expected)

        actual_worker_units = {
            name: worker_unit_imports(providers, name, names)
            for name, names in worker_signed_units.items()
        }
        if a.raw_extra_root or any(p.name == worker_raw_unit for p in raw_only):
            actual_worker_units[worker_raw_unit] = worker_unit_imports(raw_only, worker_raw_unit, worker_basic)
        signed_undefined = nm(a.prelink, undefined=True)
        if (not all(signed_undefined.get(n) == "U" and final.get(n) == "A" and n in kernel
                    for n in worker_all) or
                worker_all & set(prelink) or worker_obsolete & set(signed_undefined)):
            raise RuntimeError("actual signed CPU-worker retirement receipts missing or prior numeric join retained")
        worker_receipt_report = {
            "facility": "kernel-exact-cpu-worker-post-switch-retirement-receipt",
            "exact_native_kernel_imports": sorted(worker_all),
            "actual_worker_object_imports": actual_worker_units,
            "old_numeric_worker_imports_absent": sorted(worker_obsolete),
            "kernel_export_table_resolved": True,
            "raw_closure_kernel_resolved_scopes": [],
            "limitation": "actual private scheduler receipt imports for existing CPU contention, clock, deferred and timer diagnostics; no worker pointer or user API, arbitrary producer admission, device ownership or full RM readiness; the raw deferred domain is not executed and symbol presence alone is not runtime proof",
        }
        report["native_foundations"].append(worker_receipt_report)
    # These two native queries report only registered records for the actual
    # trusted module cookie. They don't supply admission or a drain lease.
    scatter_records_idle = "_ZN4neko3vmm10nvidia_ram21consumer_records_idleEPKv"
    user_records_idle = "_ZN4neko8user_pin21consumer_records_idleEPKv"
    cpu_record_imports = {scatter_records_idle, user_records_idle}
    backing_idle = "neko_nv_backing_idle"
    pages_idle = "neko_nv_pages_idle"
    user_pages_idle = "neko_nv_user_pages_idle"
    cpu_record_wrappers = {backing_idle, pages_idle, user_pages_idle}
    cpu_record_report = None
    if dispatch_units or any(p.name in {"nvidia.pages.o", "nvidia.user_pages.o"} for p in providers):
        # Verify the actual pre-GC typed providers and both existing native
        # parent guards, in addition to the final signed linkage. The C
        # allocation wrapper lives in the same existing port aggregate.
        record_units = (
            (providers, "nvidia.pages.o", {scatter_records_idle}, {backing_idle}, set()),
            (providers, "nvidia.user_pages.o", {user_records_idle}, {user_pages_idle}, set()),
            (providers, "nvidia.o", set(), set(), {pages_idle, user_pages_idle}),
            (providers, "nvidia.port.o", set(), {pages_idle}, {backing_idle, user_pages_idle}),
            (a.raw_provider, "pages.o", set(), {pages_idle}, {backing_idle}),
            (a.raw_provider, "port.o", set(), set(), {pages_idle, user_pages_idle}),
        )
        actual_record_units = {}
        for paths, name, expected_native, expected_defined, expected_private in record_units:
            units = [p for p in paths if p.name == name]
            if len(units) != 1:
                raise RuntimeError("actual CPU record-idle owner object missing or duplicated: " + name)
            undefined = nm(units[0], undefined=True)
            defined = nm(units[0])
            if (set(undefined) & cpu_record_imports != expected_native or
                    set(undefined) & cpu_record_wrappers != expected_private or
                    set(defined) & cpu_record_wrappers != expected_defined or
                    not all(undefined.get(n) == "U" for n in expected_native | expected_private) or
                    not all(defined.get(n) == "T" for n in expected_defined) or
                    cpu_record_imports & set(defined)):
                raise RuntimeError("actual registered CPU owner snapshot binding incomplete: " + name)
            actual_record_units[name] = {
                "native_kernel_imports": sorted(expected_native),
                "private_wrapper_definitions": sorted(expected_defined),
                "private_wrapper_imports": sorted(expected_private),
            }
        signed_undefined = nm(a.prelink, undefined=True)
        if (not all(signed_undefined.get(n) == "U" and final.get(n) == "A" and n in kernel
                    for n in cpu_record_imports) or cpu_record_imports & set(prelink) or
                not all(prelink.get(n) == "T" and final.get(n) == "T" for n in cpu_record_wrappers) or
                cpu_record_wrappers & set(signed_undefined)):
            raise RuntimeError("signed registered CPU memory snapshots or private owner guards missing or unresolved")
        cpu_record_report = {
            "facility": "kernel-registered-cpu-memory-consumer-idle-snapshots",
            "exact_native_kernel_imports": sorted(cpu_record_imports),
            "actual_owner_object_bindings": actual_record_units,
            "retained_module_private_wrappers": sorted(cpu_record_wrappers),
            "kernel_export_table_resolved": True,
            "raw_closure_kernel_resolved_scopes": [],
            "limitation": "read-only actual registered consumer records (including quarantined scatter and retained origin-retired user pins), used by existing serialized diagnostics and failed-load private parent guards; an empty list cannot establish asynchronous producer retirement or admit published unload; no new mapping, address output, user interface, device or full RM authorization; symbol presence alone is not runtime proof",
        }
        report["native_foundations"].append(cpu_record_report)
    named_file_units = [p for p in providers if p.name == "nvidia.file_state.o"]
    empty_file_units = [p for p in a.raw_provider if p.name == "rm_file_private.o"]
    if named_file_units or empty_file_units:
        if len(named_file_units) != 1 or len(empty_file_units) != 1:
            raise RuntimeError("actual native named control and empty record source units must both exist")
        named_imports = set(nm(named_file_units[0], undefined=True))
        named_required = {"neko_nv_empty_control_file_create", "neko_nv_empty_file_destroy",
                          "neko_nv_empty_file_check", "neko_nv_empty_file_poll"}
        ordinary_node = "_ZN4neko3vfs28create_owned_per_open_deviceEPKcPKNS0_16PerOpenDeviceOpsEPvPKvRj"
        poll_node = "_ZN4neko3vfs33create_owned_per_open_poll_deviceEPKcPKNS0_16PerOpenDeviceOpsEPFjPvjES6_PKvRj"
        if (not named_required <= named_imports or ordinary_node not in named_imports or poll_node in named_imports or
                not all(nm(empty_file_units[0]).get(n) == "T" for n in named_required)):
            raise RuntimeError("named control File does not use the actual opaque empty owner or preserves an event-enabled node instead")
        principal_units = [p for p in providers if p.name == "nvidia.process_os.o"]
        dispatch_units = [p for p in providers if p.name == "nvidia.o"]
        principal_observer = "neko_nv_current_principal"
        principal_relation = "neko_nv_ctl_principal_check"
        if (len(principal_units) != 1 or len(dispatch_units) != 1 or
                principal_observer not in named_imports or
                nm(principal_units[0]).get(principal_observer) != "T" or
                nm(named_file_units[0]).get(principal_relation) != "T" or
                principal_relation not in nm(dispatch_units[0], undefined=True)):
            raise RuntimeError("named control File does not retain the actual process identity observation and relation dispatch")
        publication_gate = "neko_nv_control_published_epoch"
        active_precommit_check = "neko_nv_control_precommit_check"
        if (publication_receipt_report is None or load_receipt not in named_imports or
                publication_gate not in named_imports or nm(dispatch_units[0]).get(publication_gate) != "T" or
                active_precommit_check not in nm(dispatch_units[0], undefined=True) or
                nm(named_file_units[0]).get(active_precommit_check) != "T"):
            raise RuntimeError("named control File lacks actual bound active/committed publication admission path")
        named_roots = named_required | {"neko_nv_empty_file_all_cold", "neko_nv_empty_file_counts",
            "neko_nv_empty_file_fixture_status", "neko_nv_empty_file_idle", "neko_nv_control_file_idle",
            "neko_nv_create_control_device", "neko_nv_control_publication_check", "neko_nv_ctl_checks", "neko_nv_ctl_pid_ref",
            principal_observer, principal_relation, publication_gate, active_precommit_check}
        retained = sorted(named_roots & set(prelink) & set(final))
        if set(retained) != named_roots:
            raise RuntimeError("actual named control native owner/anonymous history/retirement roots incomplete")
        vendor_file_hooks = {"nv_get_file_private", "nv_put_file_private", "nv_get_state_ptr_from_nvfp",
            "nv_acquire_file_va", "nv_release_file_va", "nv_get_event", "nv_post_event", "rm_cleanup_file_private"}
        if vendor_file_hooks & (set(prelink) | set(final)):
            raise RuntimeError("full vendor File/resource/event admission retained in signed version-only control probe")
        report["native_foundations"].append({
            "facility": "native-named-version-only-control-empty-nvfp-ownership",
            "retained_private_lifecycle_symbols": retained,
            "named_node_has_event_subscription": False,
            "historical_opener_relation_symbols": [principal_observer, principal_relation],
            "committed_publication_admission_symbols": [publication_gate, active_precommit_check],
            "limitation": "genuine permanently empty pinned nvfp and native locks per actual named File, nonrecycled role-bound lifetime and last-close; exact committed load epoch before named File admission; version/PID and integration-only scalar historical opener relation, not caller authority or raw identity; poll0/epoll unsupported, no raw vendor getter, full RM cleanup, client, device, mapping, authorization or event grant"})
    adapter_units = [p for p in providers if p.name == "nvidia.adapter_lifetime.o"]
    if adapter_units:
        def exact_adapter_unit(name, units):
            found = [p for p in units if p.name == name]
            if len(found) != 1:
                raise RuntimeError("missing actual adapter software-lifetime unit " + name)
            return found[0]
        registry_unit = exact_adapter_unit("nvidia.adapter_lifetime.o", providers)
        firmware_unit = exact_adapter_unit("nvidia.fw.o", providers)
        module_unit = exact_adapter_unit("nvidia.o", providers)
        state_unit = exact_adapter_unit("adapter_state.o", a.raw_provider)
        bridge_unit = exact_adapter_unit("bridge.o", a.raw_provider)
        log_unit = exact_adapter_unit("log_sink.o", a.raw_provider)
        port_unit = exact_adapter_unit("port.o", a.raw_provider)
        pages_unit = exact_adapter_unit("pages.o", a.raw_provider)
        native_pages_unit = exact_adapter_unit("nvidia.pages.o", providers)
        screen_unit = exact_adapter_unit("screen_os.o", a.raw_provider)
        facts_unit = exact_adapter_unit("device_facts_os.o", a.raw_provider)
        registry_roots = {"neko_nv_adapter_hold_state", "neko_nv_adapter_hold_native", "neko_nv_adapter_hold_dma",
            "neko_nv_adapter_ref_view", "neko_nv_adapter_ref_current", "neko_nv_adapter_ref_release",
            "neko_nv_adapter_lifetime_check", "neko_nv_adapter_lifetime_fault", "neko_nv_adapter_lifetime_cold",
            "neko_nv_adapter_lifetime_begin", "neko_nv_adapter_construct_view", "neko_nv_adapter_bind_pending",
            "neko_nv_adapter_lifetime_publish", "neko_nv_adapter_lifetime_abort", "neko_nv_adapter_lifetime_finish_reclaim",
            "neko_nv_adapter_lifetime_seal", "neko_nv_adapter_lifetime_close_all", "neko_nv_adapter_lifetime_next_close",
            "neko_nv_adapter_close_view", "neko_nv_adapter_lifetime_closed", "neko_nv_adapter_lifetime_next_reclaim"}
        state_roots = {"neko_nv_adapter_create", "neko_nv_adapter_seal", "neko_nv_adapter_unpublished_retire_all",
            "neko_nv_adapter_boot_clean", "neko_nv_adapter_ref_pci", "neko_nv_adapter_ref_state_check"}
        firmware_roots = {"neko_nv_firmware_snapshot_acquire", "neko_nv_firmware_snapshot_matches",
            "neko_nv_firmware_snapshot_release", "neko_nv_firmware_snapshot_idle"}
        module_roots = {"neko_nv_adapter_boot_owner_context"}
        pending_roots = {"neko_nv_dma_prepare_pending", "neko_nv_dma_prepared_request", "neko_nv_dma_detach_build",
                         "neko_nv_dma_detach_close", "neko_nv_dma_pending_request"}
        pending_locks = {"neko_nv_dma_metadata_lock", "neko_nv_dma_metadata_unlock"}
        for unit, names in ((registry_unit, registry_roots), (state_unit, state_roots),
                            (firmware_unit, firmware_roots), (module_unit, module_roots),
                            (pages_unit, pending_roots), (native_pages_unit, pending_locks)):
            defs = nm(unit)
            if not all(defs.get(name) == "T" for name in names):
                raise RuntimeError("incomplete actual software adapter owner provider " + unit.name)
        for unit, names in (
                (bridge_unit, {"neko_nv_adapter_hold_native", "neko_nv_adapter_ref_pci",
                               "neko_nv_adapter_ref_release", "neko_nv_firmware_snapshot_acquire"}),
                (firmware_unit, {"neko_nv_adapter_ref_view", "neko_nv_adapter_ref_pci", "neko_nv_adapter_ref_release"}),
                (log_unit, {"nv_get_ctl_state", "neko_nv_adapter_hold_native", "neko_nv_adapter_ref_view",
                            "neko_nv_adapter_ref_release"}),
                (port_unit, {"neko_nv_adapter_boot_clean"}),
                (pages_unit, pending_locks | {"neko_nv_adapter_bind_pending", "neko_nv_adapter_close_view",
                                             "neko_nv_adapter_hold_native", "neko_nv_adapter_hold_dma", "neko_nv_adapter_ref_release"}),
                (screen_unit, {"neko_nv_adapter_hold_native", "neko_nv_adapter_ref_state_check", "neko_nv_adapter_ref_release"}),
                (facts_unit, {"neko_nv_adapter_hold_native", "neko_nv_adapter_ref_pci", "neko_nv_adapter_ref_release"}),
                (module_unit, {"neko_nv_adapter_hold_state", "neko_nv_adapter_ref_view", "neko_nv_adapter_ref_release",
                               "neko_nv_adapter_seal", "neko_nv_adapter_unpublished_retire_all", "neko_nv_adapter_boot_clean",
                               "neko_nv_adapter_lifetime_check"}),
                (state_unit, pending_roots | {"neko_nv_adapter_boot_owner_context", "neko_nv_firmware_snapshot_idle"})):
            if not names <= set(nm(unit, undefined=True)):
                raise RuntimeError("missing actual held-adapter consumer binding in " + unit.name)
        roots = registry_roots | state_roots | firmware_roots | module_roots | pending_roots | pending_locks
        retained = sorted(roots & set(prelink) & set(final))
        if set(retained) != roots:
            raise RuntimeError("actual retained adapter lifetime and firmware ownership incomplete")
        retired_naked = {"neko_nv_adapter_native", "neko_nv_adapter_pci_provenance", "neko_nv_adapter_destroy",
                         "neko_nv_dma_attach_pending", "neko_nv_dma_detach_pending"}
        if retired_naked & (set(prelink) | set(final) | set(nm(a.prelink, undefined=True))):
            raise RuntimeError("obsolete unheld adapter or pending metadata access retained in signed probe")
        report["native_foundations"].append({
            "facility": "native-preattach-software-adapter-ticket-registry-and-verified-firmware-lifetime",
            "retained_private_lifecycle_symbols": retained,
            "retired_unheld_symbols": sorted(retired_naked),
            "limitation": "actual software-only preattach owner records, nonrecycled held tickets, terminal unpublished retirement; firmware handles retain the actual ticket through verified snapshot lifetime; private software-role fixture has no native GPU, PCI or pending descriptor; no physical GPU lifetime/hotplug runtime proof, hardware owner, device/DMA/IRQ/client or full RM admission"})
    if any(p.name == "port-core-native.o" for p in a.raw_provider):
        port_observers = {"portInitialize", "portShutdown", "portIsInitialized",
                          "neko_nv_port_native_refs", "neko_nv_log_vendor_start_status"}
        retained = sorted(port_observers & set(prelink) & set(final))
        if set(retained) != port_observers:
            raise RuntimeError("actual signed NVPort owner/refcount and native log status observer incomplete")
        report["native_foundations"].append({
            "facility": "pinned-actual-NVPort-reference-observer",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": "src/libraries/nvport/core/core.c",
            "limitation": "read-only actual private Port init count, actual native log startup status and private existing owner rollback; no refcount writes beyond original vendor initialization/shutdown, no full coreInitializeRm"})
    if any(p.name == "rm-locks-native.o" for p in a.raw_provider):
        wrapper_roots = {"rmLocksAlloc", "rmLocksFree", "neko_nv_rm_locks_native_owned",
                         "neko_nv_rm_locks_boot_check", "neko_nv_gpu_lock_boot_clean",
                         "rmGpuLockInfoInit", "rmGpuLockInfoDestroy"}
        retained = sorted(wrapper_roots & set(prelink) & set(final))
        if set(retained) != wrapper_roots:
            raise RuntimeError("actual signed native RM locks wrapper/inner ownership incomplete")
        if {"rmLocksAcquireAll", "rmLocksReleaseAll", "workItemLocksAcquire", "workItemLocksRelease"} & (set(prelink) | set(final)):
            raise RuntimeError("actual RM lock acquisition/work operation retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-native-RM-locks-wrapper-receipt",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": RM_LOCKS_SOURCE,
            "limitation": "actual mandatory outer wrapper receipt and inner empty GPU-lock registry lifecycle, duplicate and independent owner refusal; legacy macros do not evaluate SYS in pinned basic model, no actual GPU lock acquisition or OBJSYS"})
    if any(p.name == "g-fabric-native.o" for p in a.raw_provider):
        fabric_metadata = sys_child_class_metadata("Fabric") | sys_child_class_metadata("Object")
        fabric_roots = {"neko_nv_fabric_child_boot_check", "neko_nv_fabric_child_boot_clean",
                        "neko_nv_fabric_child_object_fault", "neko_nv_fabric_child_lock_fault", "neko_nv_fabric_child_storage_is",
                        "__nvoc_objCreateDynamic_Fabric", "__nvoc_dtor_Fabric", "__nvoc_objCreate_Object",
                        "fabricConstruct_IMPL", "fabricDestruct_IMPL"} | fabric_metadata
        retained = sorted(fabric_roots & set(prelink) & set(final))
        if (set(retained) != fabric_roots or
                not all(prelink.get(n) == "R" and final.get(n) == "R" for n in fabric_metadata)):
            raise RuntimeError("actual signed private Fabric empty child/original class metadata incomplete")
        # Check the actual full original unit's entire external operational
        # surface except the genuine empty constructor and destructor.
        objects = [p for p in a.raw_provider if p.name == "fabric-native.o"]
        if len(objects) != 1:
            raise RuntimeError("actual Fabric storage source provider missing or duplicated")
        operations = {n for n in nm(objects[0]) if n.startswith("fabric") and
                      n not in {"fabricConstruct_IMPL", "fabricDestruct_IMPL"}}
        if operations & (set(prelink) | set(final)):
            raise RuntimeError("actual Fabric operations/events retained in signed private child fixture")
        report["native_foundations"].append({
            "facility": "pinned-private-NVOC-empty-Fabric-child",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_sources": [v[1] for v in FABRIC_CHILD_UNITS.values()],
            "limitation": "genuine private empty Fabric storage, original invalid-node invariant before fallible ownership, original policy and destructor assertions, seven scoped refusal rollbacks; no fabric operation, event, peer, owner, capability or OBJSYS"})
    if any(p.name == "g-gpumgr-native.o" for p in a.raw_provider):
        gpu_class_metadata = set().union(*(sys_child_class_metadata(c) for c in
                                          ("Object", "OBJGPUMGR", "GpuArch", "GpuHalspecOwner")))
        gpu_child_roots = {"neko_nv_gpumgr_child_boot_check", "neko_nv_gpumgr_child_boot_clean",
                           "neko_nv_gpumgr_child_alloc_fault", "__nvoc_objCreateDynamic_OBJGPUMGR",
                           "__nvoc_objCreateDynamic_GpuArch", "__nvoc_objCreate_Object", "__nvoc_dtor_OBJGPUMGR",
                           "gpumgrConstruct_IMPL", "gpumgrDestruct_IMPL", "gpumgrDestroyPcieP2PCapsCache_IMPL",
                           "gpuarchConstruct_IMPL", "nvAssertOkFailedNoLog"} | gpu_class_metadata
        gpu_child_roots |= set().union(*(row[1] for key, row in GPUMGR_ORIGINAL_UNITS.items() if key.startswith("kern_gpu_arch_")))
        retained = sorted(gpu_child_roots & set(prelink) & set(final))
        if (set(retained) != gpu_child_roots or
                not all(prelink.get(n) == "R" and final.get(n) == "R" for n in gpu_class_metadata)):
            raise RuntimeError("actual signed private GPU manager child/real architecture metadata and assertions incomplete")
        gpu_operations = {"gpumgrRegisterGpuId", "gpumgrUnregisterGpuId", "gpumgrAttachGpu", "gpumgrGetGpuArch_IMPL",
                          "gpumgrAddSystemMIGInstanceTopo_IMPL", "gpumgrSetSystemMIGEnabled_IMPL",
                          "gpumgrCacheCreateComputeInstance_IMPL", "gpumgrCacheCreateGpuInstance_IMPL",
                          "gpumgrCacheSetMIGEnabled_IMPL", "gpumgrInitPcieP2PCapsCache_IMPL",
                          "gpumgrStorePcieP2PCapsCache_IMPL", "gpumgrGetPcieP2PCapsFromCache_IMPL",
                          "gpumgrRemovePcieP2PCapsFromCache_IMPL", "coreInitializeRm", "RmInitRm", "sysConstruct_IMPL"}
        if gpu_operations & (set(prelink) | set(final)):
            raise RuntimeError("actual GPU registration/cache entry/MIG/system operation retained in signed child fixture")
        report["native_foundations"].append({
            "facility": "pinned-private-NVOC-empty-GPU-manager-child",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": GPUMGR_CHILD_SOURCE,
            "original_gpu_manager_and_architecture_units": sorted(GPUMGR_ORIGINAL_UNITS),
            "limitation": "actual generated empty child, unchanged vendor constructor/destructor and assertions, genuine GpuArch metadata required by original destructor; no GPU or architecture child created, registration, cache entries, MIG/P2P grants or OBJSYS"})
    if any(p.name == "g-platform-native.o" for p in a.raw_provider):
        child_metadata = set().union(*(sys_child_class_metadata(cls) for cls in ("Object", "OBJPFM", "CarveoutMgr")))
        child_roots = {"neko_nv_sys_child_boot_check", "neko_nv_sys_child_boot_clean",
                       "neko_nv_sys_child_alloc_fault", "neko_nv_sys_child_mutex_fault",
                       "__nvoc_objCreateDynamic_OBJPFM", "__nvoc_objCreateDynamic_CarveoutMgr",
                       "__nvoc_objCreate_Object", "__nvoc_dtor_OBJPFM", "__nvoc_dtor_CarveoutMgr",
                       "pfmConstruct_IMPL", "initNbsiObject", "carveoutmgrConstruct_IMPL", "carveoutmgrDestruct_IMPL"} | child_metadata
        retained = sorted(child_roots & set(prelink) & set(final))
        if (set(retained) != child_roots or not all(prelink.get(n) == "R" and final.get(n) == "R" for n in child_metadata)):
            raise RuntimeError("actual signed private NVOC child classes/typed ownership incomplete")
        full_child_ops = {"coreInitializeRm", "RmInitRm", "sysConstruct_IMPL", "pfmFindAcpiId_IMPL",
                          "pfmFindDevMaskFromAcpiId_IMPL", "pfmFindDevMaskFromDodIndex_IMPL", "pfmFindDodIndex_IMPL",
                          "pfmUpdateAcpiIdMapping_IMPL", "pfmUpdateDeviceAcpiId_IMPL", "initNbsiTable", "freeNbsiTable",
                          "carveoutmgrAcquireHeap_IMPL", "carveoutmgrReleaseHeap_IMPL", "carveoutmgrAllocHeapBlock_IMPL",
                          "carveoutmgrDuplicateHeapBlock_IMPL", "carveoutmgrFreeHeapBlock_IMPL", "carveoutmgrGetHeapInfo_IMPL",
                          "carveoutmgrIsGpuAttached_IMPL", "carveoutmgrReleaseMemDesc_IMPL"}
        if full_child_ops & (set(prelink) | set(final)):
            raise RuntimeError("actual system/discovery/carveout heap operations retained in signed private child fixture")
        report["native_foundations"].append({
            "facility": "pinned-private-NVOC-platform-empty-carveout-children",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_sources": [v[1] for v in SYS_CHILD_UNITS.values()],
            "limitation": "genuine private Object parent and original generated OBJPFM and empty CarveoutMgr classes, actual defaults/identity/unwind; no OBJSYS, device discovery, attachment or resource heap"})
    if any(p.name == "system-export-native.o" for p in a.raw_provider):
        system_cache_roots = {"g_pSys", "neko_nv_sys_export_cache_boot_check",
            "neko_nv_sys_export_cache_boot_clean", "neko_nv_sys_export_cache_fixture_allowed",
            "neko_nv_sys_export_cache_fixture_cold", "neko_nv_sys_export_cache_fixture_live",
            "neko_nv_sys_export_cache_fixture_init", "neko_nv_sys_export_cache_fixture_duplicate",
            "neko_nv_sys_export_cache_fixture_lock_check", "neko_nv_sys_export_cache_fixture_free",
            "neko_nv_sys_export_cache_alloc_fault"}
        retained = sorted(system_cache_roots & set(prelink) & set(final))
        if (set(retained) != system_cache_roots or prelink.get("g_pSys") != "B" or final.get("g_pSys") != "B"):
            raise RuntimeError("actual signed private typed system cache storage/real g_pSys incomplete")
        full_system = {"coreInitializeRm", "coreShutdownRm", "RmInitRm", "RmDestroyRm",
                       "sysConstruct_IMPL", "sysDestruct_IMPL", "rmapiInitialize", "rmapiShutdown",
                       "osRmInitRm", "RmShutdownRm", "memoryexportConstruct_IMPL", "memoryexportControl_IMPL",
                       "memoryexportCtrlExportMem_IMPL", "memoryexportCtrlImportMem_IMPL", "serverAllocClient",
                       "rmapiAllocWithHandle", "rmapiFree", "neko_nv_rmapi_empty_owned",
                       "neko_nv_rmapi_shutdown_empty_owned", "neko_nv_thread_native_drain_ready",
                       "neko_nv_tls_native_entries_empty", RMAPI_STARTUP_GATE}
        if full_system & (set(prelink) | set(final)):
            raise RuntimeError("full system/client/memory export operations retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-private-typed-system-memory-export-cache-storage",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": SYSTEM_EXPORT_SOURCE,
            "preserved_OS_registry_status_caller": True,
            "limitation": "actual private typed empty storage with RW lock rollback/retirement, existing genuine g_pSys; no OBJSYS, export entries, clients or permission, full system initialization not executed"})
        report["native_foundations"].append({
            "facility": "pinned-raw-only-early-system-child-failure-ownership",
            "raw_replacement_source": SYSTEM_EXPORT_SOURCE,
            "same_compiled_system_provider": "system-export-native.o",
            "raw_early_child_failure_runtime_proved": False,
            "runtime_proved": False,
            "limitation": "source-bound early owned child/capability rollback only, same genuine system source and unchanged checked registry status caller; full root entry/late unwind and activation not executed or admitted in signed probe"})
        report["native_foundations"].append({
            "facility": "pinned-raw-only-late-system-export-failure-ownership",
            "raw_replacement_source": SYSTEM_EXPORT_SOURCE,
            "same_compiled_system_provider": "system-export-native.o",
            "required_future_gate": RMAPI_STARTUP_GATE,
            "required_pre_retirement_observers": SYSTEM_LATE_PRE_RETIRE_OBSERVERS,
            "tls_ref_transition": [2, 1],
            "raw_late_failure_runtime_proved": False,
            "runtime_proved": False,
            "limitation": "source-verified and compiled only; real late failure after successful RMAPI, actual sole internal root client and checked Free, exact empty-owned parent rollback with thread and TLS entry absence before retirement; full SYS/client not executed, pre-RMAPI common failure and normal destructor unchanged"})
    if any(p.name == "oplog-native.o" for p in a.raw_provider):
        oplog_roots = {"opEventLogConstruct", "opEventLogDestruct",
                       "neko_nv_oplog_native_idle", "neko_nv_oplog_native_empty",
                       "neko_nv_oplog_native_object_size", "neko_nv_oplog_boot_check",
                       "neko_nv_oplog_boot_clean"}
        retained = sorted(oplog_roots & set(prelink) & set(final))
        if set(retained) != oplog_roots:
            raise RuntimeError("actual signed empty operational-event-log lifecycle incomplete")
        event_operations = {"opEventLogAppend", "opevtlogAppendCperBytes", "opevtlogAppendEventGroup",
                            "opevtlogClearSimulated", "opevtlogDetachBindsForEventBuffer",
                            "opevtlogFindNextCper", "opevtlogGetRenderScratch", "opevtlogRegisterBind",
                            "opevtlogTrySetKeepNewest", "opevtlogUnregisterBind"}
        if event_operations & (set(prelink) | set(final)):
            raise RuntimeError("actual event publication/bind/render retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-empty-operational-event-log-singleton-storage",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": OPLOG_BOOT_SOURCE,
            "limitation": "actual original empty constructor/destructor, allocation refusal/rollback and cold restart; no event creation, binding, notifications, clients or OBJSYS"})
    if any(p.name == "rs-server-native.o" for p in a.raw_provider):
        server_roots = {"serverConstruct", "serverInitGlobalSharePolicies",
                        "neko_nv_server_storage_cold", "neko_nv_server_storage_empty",
                        "neko_nv_server_fixture_destroy", "neko_nv_server_boot_check",
                        "neko_nv_server_boot_clean", "neko_nv_server_fixture_owns"}
        retained = sorted(server_roots & set(prelink) & set(final))
        if set(retained) != server_roots:
            raise RuntimeError("actual signed private empty resource-server storage incomplete")
        full_entrypoints = {"serverDestruct", "serverFreeResourceTree", "serverAllocClient",
                            "serverFreeClient", "serverFreeDomain", "serverAllocResource",
                            "serverSetClientHandleBase", "serverTopLock_Prologue",
                            "serverTopLock_Epilogue", "RsResInfoInitialize", "rmapiLockAcquire"}
        if full_entrypoints & (set(prelink) | set(final)):
            raise RuntimeError("full resource-server/client/catalog operation retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-private-empty-resource-server-storage",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_sources": [unit[1] for unit in SERVER_BOOT_UNITS.values()],
            "limitation": "actual private storage, unchanged policy records, exact allocation rollback and empty destructor tail; no global server/client, rights, catalogue or full RM, raw full destructor not executed"})
    if any(p.name == "osinit-registry-native.o" for p in a.raw_provider):
        raise RuntimeError("raw-only OS registry derivative supplied as signed adapter input")
    if any(p.name == "osinit-registry-native.o" for p in raw_only):
        if {"osRmInitRm", "RmShutdownRm"} & (set(prelink) | set(final)):
            raise RuntimeError("raw-only full OS RM initialization unexpectedly retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-OS-registry-init-status-propagation",
            "raw_only_provider_artifact": "osinit-registry-native.o",
            "raw_replacement_source": OSINIT_REGISTRY_SOURCE,
            "pinned_status_caller": OSINIT_REGISTRY_CALLER,
            "runtime_proved": False,
            "limitation": "source-verified and compiled only; actual mandatory registry status propagates to original sysConstruct failure boundary, full OBJSYS and remaining failure ownership not executed"})
    if any(p.name == "rmapi-lock-native.o" for p in a.raw_provider):
        api_roots = {"rmapiLockIsOwner", "neko_nv_rmapi_lock_boot_check",
                     "neko_nv_rmapi_lock_boot_clean", "neko_nv_rmapi_lock_native_idle",
                     "neko_nv_rmapi_lock_fixture_init", "neko_nv_rmapi_lock_fixture_free",
                     "neko_nv_rmapi_lock_fixture_cold", "neko_nv_rmapi_lock_fixture_probe"}
        retained = sorted(api_roots & set(prelink) & set(final))
        if set(retained) != api_roots:
            raise RuntimeError("actual signed private RM API lock lifecycle incomplete")
        raw_startup_only = {"rmapiInitialize", "rmapiShutdown", "rmapiLockAcquire",
                            "rmapiLockRelease", "neko_nv_rmapi_empty_owned",
                            "neko_nv_rmapi_shutdown_empty_owned", RMAPI_STARTUP_GATE,
                            *NATIVE_DRAIN_HELPERS.values()}
        if (raw_startup_only & (set(prelink) | set(final)) or
                RMAPI_STARTUP_GATE in (set(nm(a.prelink, undefined=True)) |
                                       set(nm(a.final, undefined=True)) | kernel)):
            raise RuntimeError("raw-only RM API startup/acquisition or future owner gate retained in signed probe")
        report["native_foundations"].append({
            "facility": "pinned-global-RMAPI-lock-lifetime",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": RMAPI_LOCK_SOURCE,
            "limitation": "actual mandatory lock allocation/rollback, exact registry policy and real TLS slot; no RM API lock acquisition, interface/server/client construction, OBJSYS or full RM initialization"})
        report["native_foundations"].append({
            "facility": "pinned-raw-RMAPI-startup-exclusive-rollback",
            "raw_replacement_source": RMAPI_LOCK_SOURCE,
            "required_future_gate": RMAPI_STARTUP_GATE,
            "runtime_proved": False,
            "raw_tls_acquire_failure_runtime_proved": False,
            "limitation": "source-verified and compiled only; actual native lock release on failed TLS acquisition, real complete catalogue and server handle-base status, exact empty-owned stage inverse; no full SYS/client execution or normal shutdown change"})
    if set(NATIVE_DRAIN_HELPERS) <= {p.name for p in a.raw_provider}:
        report["native_foundations"].append({
            "facility": "pinned-raw-thread-TLS-pre-retirement-observers",
            "raw_observer_symbols": sorted(NATIVE_DRAIN_HELPERS.values()),
            "required_future_gate": RMAPI_STARTUP_GATE,
            "runtime_proved": False,
            "limitation": "source-verified and compiled only; actual owned CPU extent, empty thread/deferred/ISR slots and both TLS entry maps with exact expected references under future exclusive admission; no drain or cleanup of retained entries"})
    if dispatch_units or any(p.name in NATIVE_PROBE_HELPERS for p in a.raw_provider):
        helpers = set(NATIVE_PROBE_HELPERS.values())
        probe_symbols = helpers | {NATIVE_PROBE_CONTEXT}
        tls_probe = NATIVE_PROBE_HELPERS["tls-native.o"]
        thread_probe = NATIVE_PROBE_HELPERS["thread-state-native.o"]
        nvlog_probe = NATIVE_PROBE_HELPERS["nvlog-native.o"]
        # Exact compiled suppliers and actual callers: three original
        # derivative objects observed by the current authenticated module.
        # The C aggregate must retain all three helpers, not the raw SYS gate.
        units = [
            (a.raw_provider, name, {helper}, {NATIVE_PROBE_CONTEXT})
            for name, helper in NATIVE_PROBE_HELPERS.items()
        ] + [
            (a.raw_provider, "rm_start.o", set(), {NATIVE_PROBE_CONTEXT, tls_probe, thread_probe}),
            (a.raw_provider, "log_boot.o", set(), {NATIVE_PROBE_CONTEXT, tls_probe, nvlog_probe}),
            (providers, "nvidia.port.o", helpers, {NATIVE_PROBE_CONTEXT}),
            (providers, "nvidia.o", {NATIVE_PROBE_CONTEXT}, {tls_probe, thread_probe}),
        ]
        actual_units = {}
        for paths, name, expected_defined, expected_undefined in units:
            found = [p for p in paths if p.name == name]
            if len(found) != 1:
                raise RuntimeError("actual probe pre-retirement source object missing or duplicated: " + name)
            defined = nm(found[0])
            undefined = nm(found[0], undefined=True)
            if (set(defined) & probe_symbols != expected_defined or
                    set(undefined) & probe_symbols != expected_undefined or
                    not all(defined.get(n) == "T" for n in expected_defined) or
                    not all(undefined.get(n) == "U" for n in expected_undefined)):
                raise RuntimeError("actual probe pre-retirement owner binding incomplete: " + name)
            actual_units[name] = {"defined": sorted(expected_defined), "undefined": sorted(expected_undefined)}
        signed_undefined = set(nm(a.prelink, undefined=True)) | set(nm(a.final, undefined=True))
        raw_observers = set(NATIVE_DRAIN_HELPERS.values()) | {RMAPI_STARTUP_GATE}
        if (not all(prelink.get(n) == "T" and final.get(n) == "T" for n in probe_symbols) or
                probe_symbols & (signed_undefined | kernel) or
                raw_observers & (set(prelink) | set(final) | signed_undefined | kernel)):
            raise RuntimeError("signed probe pre-retirement helpers missing, external, or retaining the raw future owner gate")
        report["native_foundations"].append({
            "facility": "pinned-signed-prepublication-probe-NvLog-thread-TLS-empty-parent-observers",
            "retained_private_lifecycle_symbols": sorted(probe_symbols),
            "actual_owner_object_bindings": actual_units,
            "required_native_context": NATIVE_PROBE_CONTEXT,
            "pinned_probe_retirement_evidence_inputs": NATIVE_PROBE_RETIREMENT_EVIDENCE,
            "kernel_exports_required_for_new_observers": [],
            "runtime_proved": False,
            "limitation": "actual registered structures observed before existing synchronous SYS-absent probe parent retirements; known staged TLS2 to TLS1 to TLS0 and independent root-only owner count, no new kernel or user interface, no published unload or full SYS/producer/device admission; symbol presence alone is not runtime proof"})
    if any(p.name == "rmapi-cache-native.o" for p in a.raw_provider):
        cache_roots = {"rmapiControlCacheInit", "rmapiControlCacheFree", "rmapiControlCacheGetMode",
                       "neko_nv_rmapi_cache_fixture", "neko_nv_rmapi_cache_boot_clean",
                       "neko_nv_rmapi_cache_fixture_status", "neko_nv_rmapi_cache_native_idle",
                       "neko_nv_rmapi_cache_native_empty_owned", "neko_nv_rmapi_cache_native_lock_check"}
        retained = sorted(cache_roots & set(prelink) & set(final))
        if set(retained) != cache_roots:
            raise RuntimeError("actual signed private mandatory RMAPI cache lifecycle incomplete")
        report["native_foundations"].append({
            "facility": "pinned-empty-RMAPI-control-cache-lifetime",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": RMAPI_CACHE_SOURCE,
            "limitation": "actual empty constructor/free and fault ownership on private registry; no cache entry, control dispatch, RM client, OBJSYS or full RM initialization"})
    if any(p.name == "registry-native.o" for p in a.raw_provider):
        registry_roots = {"RmInitRegistry", "RmDestroyRegistry", "neko_nv_registry_start",
                          "neko_nv_registry_stop", "neko_nv_registry_boot_check",
                          "neko_nv_registry_boot_clean", "neko_nv_registry_native_idle",
                          "neko_nv_registry_native_generation"}
        retained = sorted(registry_roots & set(prelink) & set(final))
        if set(retained) != registry_roots:
            raise RuntimeError("actual signed native registry lifecycle incomplete")
        report["native_foundations"].append({
            "facility": "pinned-global-RM-registry-lifetime",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": "arch/nvalloc/unix/src/registry.c",
            "limitation": "actual global list/defaults, generation ownership and private failure/restart; no user registry policy, no OBJSYS or full RM initialization"})
    if any(p.name == "gpu-lock-native.o" for p in a.raw_provider):
        lock_roots = {"rmGpuLockInfoInit", "rmGpuLockInfoDestroy", "neko_nv_gpu_lock_boot_check",
                      "neko_nv_gpu_lock_boot_clean", "neko_nv_gpu_lock_native_idle",
                      "neko_nv_gpu_lock_native_empty_ready", "neko_nv_early_assertions_clear"}
        retained = sorted(lock_roots & set(prelink) & set(final))
        if set(retained) != lock_roots:
            raise RuntimeError("actual signed private global GPU-lock registry lifecycle incomplete")
        report["native_foundations"].append({
            "facility": "pinned-global-GPU-lock-registry-lifetime",
            "retained_private_lifecycle_symbols": retained,
            "raw_replacement_source": GPU_LOCK_SOURCE,
            "limitation": "actual version-pinned global constructor/destructor and failure ownership, private no-OBJSYS fixture only; no real GPU lock acquire, driver/device ownership or successful full RM startup claimed; raw audit selects the single authentic derivative, not both vendor units"})
    report.update(schema_version=1, roots=list(ROOTS),
                  vendor_artifact=a.vendor.name, module_provider_artifacts=[p.name for p in providers],
                  raw_pre_gc_provider_artifacts=[p.name for p in a.raw_provider],
                  raw_only_provider_artifacts=[p.name for p in raw_only],
                  raw_only_provider_aliases=raw_only_aliases,
                  raw_runtime_extra_roots=list(a.raw_extra_root),
                  coalesced_byte_identical_inputs=aliases,
                  limitations=["symbol presence is not a functional ABI or hardware guarantee",
                               "no native provider found means absent from inspected native source-object and release exports, not proof the semantic port is impossible",
                               "pre-GC provider presence does not certify that activating it is safe or compatible",
                               "vendor-only namespace collisions require real provider selection, not symbol subtraction",
                               "no artifact produced by this audit is shipped or signed"])
    report["combined_link"] = link_attempt(a.ld, a.out, [a.vendor, *providers], "combined")
    if a.vendor_manifest and a.source_dir:
        vendor_units = [Path(line) for line in a.vendor_manifest.read_text().splitlines() if line]
        if not vendor_units or any(not p.is_file() for p in vendor_units):
            raise RuntimeError("native upstream object manifest missing or incomplete")
        raw_inputs, replacements, raw_aliases, release_only = select_raw(
            vendor_units, a.raw_provider + raw_only, providers, a.source_dir, a.native_init_manifest,
            a.gpu_lock_manifest, a.rmapi_cache_manifest, a.rmapi_lock_manifest,
            a.osinit_registry_manifest, a.server_boot_manifest, a.oplog_boot_manifest,
            a.system_export_manifest, a.rm_locks_manifest, a.sys_child_manifest, a.gpumgr_child_manifest,
            a.fabric_child_manifest)
        report["raw_combined_link"] = link_attempt(a.ld, a.out, raw_inputs, "raw-combined")
        report["raw_combined_link"]["vendor_unit_count"] = len(vendor_units)
        report["raw_combined_link"]["input_object_count"] = len(raw_inputs)
        report["raw_combined_link"]["explicit_source_unit_replacements"] = replacements
        report["raw_combined_link"]["coalesced_byte_identical_inputs"] = raw_aliases
        report["raw_combined_link"]["release_only_alternatives"] = release_only
        raw_link = report["raw_combined_link"]
        raw_link["raw_only_provider_artifacts"] = [p.name for p in raw_only]
        raw_link["scope"] = "same startup/driver roots, actual raw-only providers eligible; non-shippable"
        annotate_raw_link(raw_link, kernel)
        expect_rmapi_startup_gate = any(p.name == "rmapi-lock-native.o" for p in a.raw_provider)
        if (expect_rmapi_startup_gate and
                RMAPI_STARTUP_GATE not in raw_link.get("explicit_future_integration_gates", [])):
            raise RuntimeError("actual raw startup-exclusive future owner dependency not unresolved")
        if a.raw_extra_root:
            expanded = link_attempt(a.ld, a.out, raw_inputs, "raw-runtime-extended", a.raw_extra_root)
            expanded["scope"] = "additional runtime lifecycle/transport roots; non-shippable, distinct from startup-only counts"
            expanded["raw_only_provider_artifacts"] = [p.name for p in raw_only]
            annotate_raw_link(expanded, kernel)
            if (expect_rmapi_startup_gate and
                    RMAPI_STARTUP_GATE not in expanded.get("explicit_future_integration_gates", [])):
                raise RuntimeError("actual extended raw startup-exclusive future dependency not unresolved")
            if "actual_missing_after_kernel_export_table" in expanded and "actual_missing_after_kernel_export_table" in raw_link:
                base = {x["symbol"] for x in raw_link["actual_missing_after_kernel_export_table"]}
                ext = {x["symbol"] for x in expanded["actual_missing_after_kernel_export_table"]}
                expanded["additional_missing_vs_raw_startup_roots"] = sorted(ext - base)
            report["raw_runtime_extended_link"] = expanded
        if a.device_path_audit:
            # Same provider inputs and startup roots as the baseline. Also
            # root transport lifecycle if provided, then exact vendor
            # device entries, so the device result is a distinct superset
            # and cannot be mistaken for the startup or queue-only counts.
            device = link_attempt(a.ld, a.out, raw_inputs, "raw-device-path",
                                  tuple(a.raw_extra_root) + DEVICE_ROOTS)
            device["scope"] = "actual vendor PCI dGPU probe/private state, init/stop, IRQ/timer and client ABI roots; diagnostic-only, no calls executed"
            device["vendor_device_root_groups"] = {group: list(roots) for group, roots in DEVICE_ROOT_GROUPS.items()}
            device["raw_only_provider_artifacts"] = [p.name for p in raw_only]
            device["native_runtime_roots_included"] = list(a.raw_extra_root)
            device["source_reviewed_early_prerequisites"] = list(DEVICE_PREREQUISITES)
            annotate_raw_link(device, kernel)
            if (expect_rmapi_startup_gate and
                    RMAPI_STARTUP_GATE not in device.get("explicit_future_integration_gates", [])):
                raise RuntimeError("actual device raw startup-exclusive future dependency not unresolved")
            for label, prior in (("raw_startup", raw_link),
                                 ("raw_runtime_extended", report.get("raw_runtime_extended_link"))):
                if (prior is not None and "actual_missing_after_kernel_export_table" in prior and
                    "actual_missing_after_kernel_export_table" in device):
                    base = {x["symbol"] for x in prior["actual_missing_after_kernel_export_table"]}
                    extended = {x["symbol"] for x in device["actual_missing_after_kernel_export_table"]}
                    added = sorted(extended - base)
                    device["additional_missing_vs_" + label] = added
                    device["additional_missing_count_vs_" + label] = len(added)
                    device["additional_missing_by_boundary_vs_" + label] = dict(sorted(Counter(
                        startup_boundary(name)["startup_boundary"] for name in added).items()))
            report["raw_device_path_link"] = device

    if ram_fixture_report is not None:
        for scope in ("raw_combined_link", "raw_runtime_extended_link", "raw_device_path_link"):
            closure = report.get(scope)
            if closure and closure["status"] == "relocatable-only-not-a-driver":
                if ram_fixture not in closure["resolved_by_kernel_exports"]:
                    raise RuntimeError("actual ordinary per-open RAM fixture import not resolved by kernel export table in " + scope)
                ram_fixture_report["raw_closure_kernel_resolved_scopes"].append(scope)
    if load_receipt_report is not None:
        for scope in ("raw_combined_link", "raw_runtime_extended_link", "raw_device_path_link"):
            closure = report.get(scope)
            if closure is not None:
                if (closure["status"] != "relocatable-only-not-a-driver" or
                        load_receipt not in closure["resolved_by_kernel_exports"]):
                    raise RuntimeError("actual NVIDIA load invocation query not resolved by kernel export table in " + scope)
                load_receipt_report["raw_closure_kernel_resolved_scopes"].append(scope)
    if publication_receipt_report is not None:
        for scope in ("raw_combined_link", "raw_runtime_extended_link", "raw_device_path_link"):
            closure = report.get(scope)
            if closure is not None:
                if (closure["status"] != "relocatable-only-not-a-driver" or
                        publication_receipt not in closure["resolved_by_kernel_exports"]):
                    raise RuntimeError("actual NVIDIA committed publication query not resolved by kernel export table in " + scope)
                publication_receipt_report["raw_closure_kernel_resolved_scopes"].append(scope)

    if worker_receipt_report is not None:
        for scope in ("raw_combined_link", "raw_runtime_extended_link", "raw_device_path_link"):
            closure = report.get(scope)
            if closure is not None:
                if (closure["status"] != "relocatable-only-not-a-driver" or
                        not worker_all <= set(closure["resolved_by_kernel_exports"]) or
                        worker_obsolete & {x["symbol"] for x in closure["unresolved"]}):
                    raise RuntimeError("actual new kernel worker receipts not resolved or old numeric join retained in " + scope)
                worker_receipt_report["raw_closure_kernel_resolved_scopes"].append(scope)
    if cpu_record_report is not None:
        for scope in ("raw_combined_link", "raw_runtime_extended_link", "raw_device_path_link"):
            closure = report.get(scope)
            if closure is not None:
                if (closure["status"] != "relocatable-only-not-a-driver" or
                        not cpu_record_imports <= set(closure["resolved_by_kernel_exports"]) or
                        cpu_record_wrappers & {x["symbol"] for x in closure["unresolved"]}):
                    raise RuntimeError("actual registered CPU owner snapshot imports missing or unresolved in " + scope)
                cpu_record_report["raw_closure_kernel_resolved_scopes"].append(scope)

    (a.out / "native.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    (a.out / "startup-native.imports").write_text("".join(n+"\n" for n in sorted(imports)))
    (a.out / "startup-native.remaining").write_text("".join(x["symbol"]+"\n" for x in report["unimplemented_or_unretained"]))
    print("native full-closure audit:",
          report["vendor_import_count"], "vendor imports,",
          len(report["resolved_by_native_module"]), "retained module providers,",
          len(report["resolved_by_kernel_export_table"]), "kernel providers,",
          len(report["no_native_provider_found"]), "no native provider names,",
          len(report["present_before_gc_not_retained_export"]), "present but unretained exports,",
          len(report["vendor_module_definition_overlaps"]), "definition overlaps;",
          report["combined_link"]["status"])
    if "raw_combined_link" in report:
        print("raw link:", report["raw_combined_link"]["status"],
              len(report["raw_combined_link"]["explicit_source_unit_replacements"]),
              "explicit source-unit replacements",
              len(report["raw_combined_link"].get("actual_missing_after_kernel_export_table", [])),
              "missing in successful raw closure (zero if link blocked)")
    if "raw_runtime_extended_link" in report:
        expanded = report["raw_runtime_extended_link"]
        print("raw runtime extension:", expanded["status"],
              expanded.get("actual_missing_vendor_or_native_abi_count", "unavailable"), "missing ABI symbols,",
              len(expanded.get("explicit_future_integration_gates", [])), "explicit future integration gates")
    if "raw_device_path_link" in report:
        dev = report["raw_device_path_link"]
        print("raw device path:", dev["status"], len(DEVICE_ROOTS), "additional actual vendor roots,",
              dev.get("actual_missing_vendor_or_native_abi_count", "unavailable"), "missing ABI symbols,",
              len(dev.get("explicit_future_integration_gates", [])), "future integration gates,",
              len(dev.get("additional_missing_vs_raw_startup", [])), "additional unresolved vs global startup")
    print("report:", a.out / "native.json")
    if (report["external_linux_thunks"] or report.get("raw_combined_link", {}).get("actual_external_linux_thunks") or
        report.get("raw_runtime_extended_link", {}).get("actual_external_linux_thunks") or
        report.get("raw_device_path_link", {}).get("actual_external_linux_thunks")):
        raise SystemExit("native codegen unexpectedly requires external Linux thunks")


if __name__ == "__main__":
    main()
