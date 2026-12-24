# GA106 native RM: source-reviewed prerequisites (620.73.04)

This is a planning inventory for the **non-shippable** native closure, not a
list of permission grants, device functionality, or successful initialization.
The signed probe/control module still does not execute full RM, start the GSP,
deliver GPU interrupts, allocate VRAM or render on the RTX 3060.

## Measured scope

The last inspected native audit after the immutable MCFG provider (#83)
reported 56 missing vendor/native ABI names for the global roots, 56 plus two
explicit future owner predicates for the extended runtime roots, and 126 plus
the same two predicates for the device-path roots. Thus 70 further ABI names
appear in the device-path closure. All 126 names in that particular snapshot
are grouped exactly once below. Static closure includes potential dispatch
targets and architecture-specific features; it is not a dynamic trace of
ordinary GA106 startup. Do not remove upstream units to shrink these counts.

The two additional native predicates are
`neko_nv_full_rm_work_ready` and `neko_nv_full_rm_device_work_ready`. They denote
real future initialized system/device ownership, including appropriate locks
and producer lifetime. They must never be answered with fake readiness.

The inventory retains the ten names from the implemented #85 optional
service-absence change because it describes the earlier measured audit, not a
predicted new count. The independently implemented #84 constrained CPU-RAM
diagnostic also does not authorize any DMA. Re-run the actual native audit
after the integration gates; do not arithmetically predict a reduction.

## Actual sequence and current boundary

1. **Native root prerequisites.** Real NVPort, registry/HAL metadata,
   immutable platform provenance, TLS/thread-state, NvLog/DBG, and the
   root-only system capability metadata tree have their own ownership and
   cleanup. The probe profile is not an initialized `OBJSYS`. A future fresh
   full-root loader must not reuse the private bootstrap database or debug
   owner. It requires all actual providers and the checked
   `coreInitializeRm` / `sysConstruct_IMPL` unwind, without deleting children
   ahead of their dependent resource server, locks and TLS or blindly
   invoking shutdown after a failed constructor. The source-reviewed
   #74b full-root correction remains separate from the independent native
   library failure fixtures.
2. **Real device admission.** In pinned
   `arch/nvalloc/unix/src/osinit.c:RmInitPrivateState`, the non-SoC path
   reads three boot registers through a genuine register mapping, allocates
   `nv_priv_t`, registers the GPU ID with the real GPU manager, chooses an
   IOVA space from `nv_requires_dma_remap`, then negotiates the architecture
   DMA width. The existing physical BOOT42 read, validated firmware files,
   software-only reservation, and reported width are not this constructor.
   The Linux Boolean remap query reflects its actual DMA path, not simply
   presence or absence of a DMAR/IVRS table. No native answer until the
   device/requester ownership and mapping mode are established.
3. **Actual adapter and firmware.** The real driver must own the register
   aperture, IRQ/deferred producers, authorized DMA mappings and the
   underlying memory before `RmInitAdapter` can run. The verified GSP
   files/staged host data are not GPU execution. Actual driver setup,
   GPU manager/engine HAL, firmware/GSP response, resource-server
   registration, and device minor/capability metadata must complete in
   their genuine vendor order. An active/unknown boot display or firmware
   DMA/IRQ blocks software preattach; do not clear it opportunistically.
4. **Client operations and teardown.** Real per-open File state, RM-client
   authorization, event delivery, memory ownership, mappings and
   domain/producer draining are required. The version-only protected
   control endpoint and ordinary File/epoll/descriptor tests do not grant
   RM client access. Teardown must quiesce device producers and release
   mappings before backing storage, stop/flush true workers and timers,
   release actual registered device/private state, and finally release
   global owners. A relocatable diagnostic is never substituted for
   this lifecycle.

## Next implementable native milestones

These are proposed bounded implementations, subject to the coordinator's
approval and fresh integration gates. They can be validated without trying
to start an incomplete full RM or using physical GPU writes.

- **Exact per-open RM-private owner foundation.** The pinned Linux
  `nv_alloc_file_private` creates a genuinely zero-initialized
  `nv_file_private_t` with its native wait queue, event lock, file-VA
  RW semaphore and empty mapping list. The existing protected native
  control File, exact File/slot identities, and readiness watches are now
  sufficient substrates for an actual initial per-open owner record.
  Implement a kernel-only lifetime-backed native OS-private reference
  service (actual held File, bounded nonrecycled identity, exact typed
  owner); never derive a device from a numerical descriptor or give
  probe-only files a full RM identity. A private anonymous no-resource
  fixture can prove independent actual opens, duplicate/last-close,
  unsupported/wrong-type and stale identity rejection, and actual
  lifetime of the VA lock/list. Only a real initialized control/device
  owner can admit the eventual vendor client ABI and event posting.
  Keep raw-only vendor entry points gated, and do not invoke
  `rm_cleanup_file_private` on synthetic clients or prior to full RM.
- **Mediated PCI configuration provenance.** The verified MCFG copy
  provider supplies a trusted single compatible table snapshot; it does
  not map ECAM. The pinned chipset code has a genuine OS property for a
  platform that forbids direct PCI config mappings and uses OS PCI
  accessors, but sets its config-accessible state in that path. The
  current native NVIDIA callback deliberately only opens supported
  NVIDIA functions; chipset host bridge/upstream root-port enumeration
  also needs genuine native read-only bridge provenance/access. Build
  bounded exact requester-to-bridge path evidence from actual enumerated
  native PCI functions, with checked live identity/ranges and an
  explicit read-only role, rather than broad foreign mapping access.
  Test an actual QEMU ancestor/child PCI fixture and independent
  missing/ambiguous/unrelated refusal. Do not set the vendor
  no-direct-mapping capability as ready before the actual mediated path
  meets its consumers, and do not add config writes or direct ECAM
  access without real device/bridge ownership. The #83 table ABI remains
  separate from actual chipset consumer execution.
- **Actual native timer/producer ownership.** Pinned
  `nv_start_rc_timer` schedules the real periodic RM callback;
  `RmInitAdapter` invokes it before reporting native adapter success,
  and currently ignores its return value. Native high-resolution HPET
  deadlines have an isolated integration profile, not ordinary RM
  owner admission, and native cancellation can leave an already admitted
  callback running. Develop bounded native real deadline/periodic
  ownership and synchronous producer drain with the appropriate
  context, generation, replacement/cancel and last-callback retirement
  tests on actual native clocks. A private harmless callback fixture
  never stands in for the real RM callback. The nano-timer route must
  use the pinned hard-interrupt-to-deferred-work contract with actual
  ready thread-state, GPU, IRQ and work owner, not simply run the callback
  on an arbitrary passive thread. The device layer must establish
  successful timer/queue admission; no void success stub or ignored failed
  timer arm.

The CPU-only native private RAM and page-pin milestones (#75, #77, #84)
are reusable foundations, but a real user-page registration into RM
requires an actual lease-to-memory-descriptor owner transfer and validated
DMA/domain lifecycle. The pinned `nv_register_user_pages` exposes the
held pages' physical addresses only to its genuine kernel memory
descriptor, and `osmemdesc.c` then maps through the actual IOMMU path.
Do not replace that operation with arbitrary PFN lookup or a non-NULL
handle pretending to authorize device access. The coherent physical,
foreign guest, scatter-gather and peer registration paths have their own
resource owners, not a universal address-as-token contract.

## Exact source-reviewed inventory

Paths refer to the pinned upstream source. Categories state the relevant
ownership or service boundary, not that a particular execution reaches each
symbol. For an optional contract, the exact build/service absence must be
established independently; a missing implementation alone is not evidence
that an optional call is safe to report as successful.

### Authorization and real capability ownership (3)
`arch/nvalloc/unix/src/os.c:osRmCapAcquire/Release`, Linux `nv-caps.c`.
Actual authority, exact current descriptor/type and matched retained
reference, including cleanup context. Read-only capability metadata is
not a grant. The native owner/slot-generation substrate is not a license
to close an arbitrary numeric FD.

- `nv_acquire_fabric_mgmt_cap`, `os_nv_cap_close_fd`, `os_nv_cap_validate_and_dup_fd`.

### Typed RM file-private references, VA list and events (9)
`kernel-open/nvidia/nv.c:nv_alloc_file_private,nv_get_file_private,nv_put_file_private,nv_post_event,nv_get_event`;
`nv-mmap.c:nv_acquire_file_va/nv_release_file_va`;
`osapi.c:rm_cleanup_file_private` and `escape.c` retain actual control
references. Actual owner-held File and native lock; no numeric reuse or
fake event/client registration.

- `nv_acquire_file_va`, `nv_get_file_private`, `nv_get_state_ptr_from_nvfp`, `nv_match_gpu_os_info`, `nv_is_gpu_accessible`, `nv_post_event`, `nv_put_file_private`, `nv_release_file_va`, `nv_get_event`.

### Activated adapter identity and device minor (2)
`nv.c:nv_get_adapter_state,nv_linux_assign_minor_locked,nv_get_dev_minor`;
`os.c` uses the minor for actual device metadata. Return only a live
registered device owner; a read-only probe state or array index is not a
published RM device/minor.

- `nv_get_adapter_state`, `nv_get_dev_minor`.

### Actual GPU mapping and revocation lifetime (8)
`nv-mmap.c`, `dynamic-power.c`, `escape.c` and `os-mlock.c`. Require
per-device owner/admission and correctly synchronized mapping state, real
user page-table and backing lifetime, DMA release, exact close/revocation.
A CPU-only private user pin or ordinary shared-file mapping lease is not
this GPU mapping interface.

- `nv_acquire_mmap_lock`, `nv_release_mmap_lock`, `nv_get_all_mappings_revoked_locked`, `nv_set_safe_to_mmap_locked`, `nv_revoke_gpu_mappings`, `nv_alloc_user_mapping`, `nv_free_user_mapping`, `os_lookup_user_io_memory`.

### Actual page/import registration (7)
`nv.c:nv_register_user_pages,nv_register_phys_pages,nv_register_sgt,nv_alias_pages`;
`osmemdesc.c` creates and releases real kernel memory descriptors. Require
the exact original page/foreign import owner and a reversible lifetime
that restores the actual imported token before unpin. Physical/guest/carveout
memory, ordinary native RAM, and foreign SGT are separate resource types.

- `nv_alias_pages`, `nv_register_phys_pages`, `nv_unregister_phys_pages`, `nv_register_user_pages`, `nv_unregister_user_pages`, `nv_register_sgt`, `nv_unregister_sgt`.

### NUMA, coherent memory and page retirement (7)
`os-interface.c:os_alloc_pages_node,os_numa_add_gpu_memory,os_numa_remove_gpu_memory`;
`os.c` and `nv.c:nv_get_egm_info`. Actual native topology/NUMA or memory
hotplug and coherent GPU backing are required, not a guessed zone, ordinary
private RAM statistics or arbitrary physical addresses. Conditional
unsupported service contracts must retain the exact output/error semantics.

- `os_alloc_pages_node`, `os_numa_memblock_size`, `os_offline_page_at_address`, `os_get_numa_node_memory_usage`, `os_numa_add_gpu_memory`, `os_numa_remove_gpu_memory`, `nv_get_egm_info`.

### Actual device DMA domain, IOVA and peer mapping (17)
`nv.c:nv_requires_dma_remap`, `nv-dma.c`, `nv-dmabuf.c`, and
`os.c/osmemdesc.c`. Actual selected domain and requester, coherent/cache
ownership, authorized typed attachment, matched map/unmap/release. Fabric
system-memory windows require a real domain and actual admitted range.
No mapping permission follows from firmware scope, reported address width,
CPU-only low RAM, a BAR descriptor, or a software reservation.

- `nv_dma_cache_invalidate`, `nv_dma_import_dma_buf`, `nv_dma_import_from_fd`, `nv_dma_import_sgt`, `nv_dma_map_mmio`, `nv_dma_map_peer`, `nv_dma_release_dma_buf`, `nv_dma_release_sgt`, `nv_dma_unmap_mmio`, `nv_dma_unmap_peer`, `nv_register_peer_io_mem`, `nv_unregister_peer_io_mem`, `os_iommu_sva_bind`, `os_iommu_sva_unbind`, `nv_requires_dma_remap`, `nv_dma_init_sysmem_window_for_fabric_access`, `nv_dma_destroy_sysmem_window_for_fabric_access`.

### Device timer and interrupt routes (7)
`nv-nano-timer.c`, `nv.c:nv_start_rc_timer/nv_stop_rc_timer`,
`osapi.c:rm_run_rc_callback/rm_run_nano_timer_callback`. Exact real
device/IRQ producer and thread-state/queue lifetime; SoC IRQs additionally
need platform-specific ownership. No fabricated timer delivery.

- `nv_cancel_nano_timer`, `nv_create_nano_timer`, `nv_destroy_nano_timer`, `nv_start_nano_timer`, `nv_start_rc_timer`, `nv_stop_rc_timer`, `nv_control_soc_irqs`.

### UVM service and producer boundaries (5)
Linux `nv_uvm_interface.c` and native UVM scheduling/IRQ integration.
Pinned no-UVM build has a status-only suspend/resume branch, but no
successful suspension of an actual device can be claimed and real queue
callbacks require their actual UVM service/producer. Do not add
successful no-op operations to reduce the closure.

- `nv_schedule_uvm_drain_p2p`, `nv_schedule_uvm_isr`, `nv_schedule_uvm_resume_p2p`, `nv_uvm_resume`, `nv_uvm_suspend`.

### Real power, console and reset coordination (6)
`nv.c`, `os-interface.c:os_disable_console_access/os_enable_console_access`,
`dynamic-power.c`. Actual display/console ownership and audio companion,
power and reset capability; no blanket no-op console lock or reset
support. Pinned idle/not-idle optional failure depends on actual runtime
PM absence, not a successful transition.

- `nv_audio_dynamic_power`, `os_is_bif_reset_supported`, `os_disable_console_access`, `os_enable_console_access`, `nv_indicate_idle`, `nv_indicate_not_idle`.

### Explicit actual absent desktop services (#85 source, 10 in measured snapshot)
`nv-acpi.c` no events/namespace branch, `nv-i2c.c` no I2C branch,
`nv.c` no runtime PM branch, and the suspend-notifier policy from
`os-interface.c`/`nv-reg.h`. Source implementation reports actual native
service absence, zero registered AML handles, unchanged power outputs and
status-only unsupported; I2C registration returns NULL, and nonexistent
service controls perform no operation. Not a device power or I2C grant.
Await actual next integration/audit measurement.

- `nv_allow_runtime_suspend`, `nv_disallow_runtime_suspend`, `nv_dynamic_power_available`, `os_supports_kernel_suspend_notifiers`, `nv_acpi_methods_init`, `nv_acpi_methods_uninit`, `nv_acpi_get_powersource`, `nv_acpi_d3cold_dsm_for_upstream_port`, `nv_i2c_add_adapter`, `nv_i2c_del_adapter`.

### Raw firmware-table fallback (1)
`chipset_pcie.c:GetRsdtXsdtTablesAddr` calls
`osGetAcpiRsdpFromUefi` then may perform direct firmware scans. Actual
bounded MCFG copy is an alternative OS contract, not this raw RSDP
address. Keep arbitrary/raw firmware mapping unavailable.

- `os_get_acpi_rsdp_from_uefi`.

### SPDM cryptography and trust (7)
`spdm.c`, Linux `libspdm_x509.c`, `libspdm_rsa.c`,
`libspdm_rsa_ext.c`, `libspdm_ec.c`. Genuine cryptographic backend and
trusted anchor/chain verification, complete strict DER consumption,
appropriate key policy and authenticated entropy; no signing/key-generation
or backend-ready assertion from public parsing/math fixtures. The pinned
`generated/g_conf_compute_nvoc.c:confComputeIsSpdmSupported` true HAL
list begins with GH100 and later chip families; GA106 takes the actual
default false HAL. This is evidence of the ordinary GA106 non-CC path's
feature boundary, not permission to drop source units or weaken any
firmware/authentication path. Unknown/active confidential platform
facts remain blocking.

- `libspdm_check_crypto_backend`, `libspdm_ecdsa_sign`, `libspdm_rsa_new`, `libspdm_rsa_pss_sign`, `libspdm_rsa_set_key`, `libspdm_x509_verify_cert`, `libspdm_x509_verify_cert_chain`.

### TDISP / confidential-device protection and certificate transport (5)
`nv.c:nv_detect_conf_compute_platform`, `os-interface.c`,
`osinit.c:RmSetupRegisters`. Actual platform/TDISP policy and protected
device mapping, not a guessed disabled bit or an ordinary BAR mapping.
Pinned certificate-transport absent branches are architecture-specific,
not fabricated certificate/trust results.

- `os_is_tdisp_tdi_run_state`, `os_tdisp_enabled`, `os_map_device_paddr_range_protected`, `os_read_device_cert_digests`, `os_read_device_certificate`.

### SoC device-specific resources and optional services (17)
`nv-clk.c`, `nv-ipc-soc.c`, `nv-imp.c`,
`nv-os-carveout-memory.c`, `nv-platform.c`, `nv.c`, `os-interface.c`.
Tegra clock, display stream/syncpoint, carveout, display bandwidth, DCE
IPC and power-domain services require real platform resources and
registration. Some pinned absent-service branches return explicit
NOT_SUPPORTED or false, with exact untouched/zero output rules; the
ordinary x86 GA106 path is not a Tegra client. Do not invent physical
stream IDs, memory, clock or successful IPC.

- `nv_disable_clk`, `nv_enable_clk`, `nv_get_max_freq`, `nv_set_freq`, `nv_get_disp_smmu_stream_ids`, `nv_get_syncpoint_aperture`, `nv_get_carveout_info`, `nv_imp_get_import_data`, `nv_imp_get_uefi_data`, `nv_imp_icc_set_bw`, `nv_tegra_dce_client_ipc_send_recv`, `nv_tegra_dce_register_ipc_client`, `nv_tegra_dce_unregister_ipc_client`, `nv_tegra_get_rm_interface_type`, `os_tegra_igpu_perf_boost`, `nv_pci_tegra_pm_init`, `nv_pci_tegra_pm_deinit`.

### Architecture-conditional features (2)
`nv-pci.c:nv_pci_cxl_set_caching` actual CXL support/register path;
`nv.c:nv_flush_coherent_cpu_cache_range` AArch64 cache-maintenance branch.
An exact unsupported platform condition may establish an absent-service
contract; no broad cache-flush no-op or actual cache enable claim.

- `nv_pci_cxl_set_caching`, `nv_flush_coherent_cpu_cache_range`.

### Legacy VBIOS emulator I/O and memory window (7)
`vbioscall.c`, `os-interface.c:os_io_read/write_*`, `nv.c:nv_get_updated_emu_seg`.
Actual validated emulator/device resource ownership of permitted I/O
ports and memory window. No arbitrary port I/O or fabricated ranges.
This remains distinct from verified GSP firmware staging.

- `nv_get_updated_emu_seg`, `os_io_read_byte`, `os_io_read_dword`, `os_io_read_word`, `os_io_write_byte`, `os_io_write_dword`, `os_io_write_word`.

### Optional native accounting service (6)
`os-interface.c` DMEM/MISC conditional branches, `memacct.c` controller
selection. Native controller absence is already reported. Actual
reference/charge/pool and deregistration semantics need a real service
when reachable; do not forward the pinned no-controller success status
as if a memory charge or registered region had been performed.

- `os_cgroup_get`, `os_cgroup_put`, `os_dmem_cgroup_try_charge`, `os_dmem_cgroup_uncharge`, `os_dmem_cgroup_register_region`, `os_dmem_cgroup_unregister_region`.
