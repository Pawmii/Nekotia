# Keep the experimental driver and its kernel in a separate build tree.
.PHONY: nvidia test-nvidia
nvidia test-nvidia:
	$(MAKE) NVIDIA=1 BUILD=$(NV_BUILD) $(NV_BUILD)/drivers/nvidia.sys $(if $(filter nvidia,$@),iso,check-nvidia test)

.PHONY: nvidia-audit
nvidia-audit:
	$(MAKE) NVIDIA=1 BUILD=$(NV_BUILD) audit-rm

.PHONY: nvidia-native-audit
nvidia-native-audit:
	$(MAKE) NVIDIA=1 BUILD=$(NV_BUILD) audit-native-rm

ifeq ($(NVIDIA),1)
DRIVER_NAMES += nvidia
KERNEL_LDFLAGS += -u crypto_sha512 -u _ZN4neko7display13boot_snapshotERNS0_23BootFramebufferSnapshotE
KERNEL_LDFLAGS += -u _ZN4neko11cc_platform16classifier_checkEv -u _ZN4neko11cc_platform30permits_nonconfidential_configERKNS0_6ReportE -u _ZN4neko11cc_platform7inspectEv
KERNEL_LDFLAGS += -u _ZN4neko3vfs11check_ownedEPKcPKvj -u _ZN4neko3vfs11mkdir_ownedEPKcPKvRj -u _ZN4neko3vfs12remove_ownedEPKcPKvj -u _ZN4neko3vfs21owned_namespace_checkEv -u _ZN4neko3vfs21create_owned_metadataEPKcPKvmS4_Rj -u _ZN4neko3vfs23check_owned_metadata_fdEmPKv
# Actual anonymous control fixture and exact final owned node publication.
KERNEL_LDFLAGS += -u _ZN4neko3vfs20check_owned_per_openEPNS0_4FileEPKcPKNS0_16PerOpenDeviceOpsEPKvj -u _ZN4neko3vfs20open_per_open_objectEPKNS0_16PerOpenDeviceOpsEPvjRPNS0_4FileE -u _ZN4neko3vfs28create_owned_per_open_deviceEPKcPKNS0_16PerOpenDeviceOpsEPvPKvRj
KERNEL_LDFLAGS += -u _ZN4neko12system_facts12low_power_s0Ev -u _ZN4neko12system_facts15parser_selftestEv -u _ZN4neko12system_facts16notebook_chassisEv -u _ZN4neko12system_facts23acpi_inventory_completeEv -u _ZN4neko3pci18inventory_completeEv
KERNEL_LDFLAGS += -u _ZN4neko14acpi_namespace6reportEv
# Native optional service inventory, not GPU power or I2C authority.
KERNEL_LDFLAGS += -u _ZN4neko15driver_services6reportEv
# Exact trusted firmware copy service, no physical mapping interface.
KERNEL_LDFLAGS += -u _ZN4neko9acpi_mcfg5stateEv -u _ZN4neko9acpi_mcfg4copyERNS0_5TableE -u _ZN4neko9acpi_mcfg8selftestEv
# Bounded mediated ancestor read evidence only; no configuration write or raw ECAM grant.
KERNEL_LDFLAGS += -u _ZN4neko3pci13read_upstreamEjjjjRj -u _ZN4neko3pci16resolve_upstreamEjRNS0_13UpstreamRouteE -u _ZN4neko3pci23upstream_route_selftestEv
# Native harmless File/ref fixture only; no vendor cap fd or issuer exports.
KERNEL_LDFLAGS += -u _ZN4neko10capability13fixture_checkEPNS_3vfs4FileES3_
KERNEL_LDFLAGS += -u _ZN4neko4proc19fd_diagnostic_checkEm -u _ZN4neko4proc18fd_diagnostic_stepEm -u _ZN4neko4proc25fd_reservation_diagnosticEm
# Exact native integration fixture, not general per-open mapping exports.
KERNEL_LDFLAGS += -u _ZN4neko4proc20per_open_ram_fixtureEm
# Exact authenticated synchronous driver-load identity, not full RM admission.
KERNEL_LDFLAGS += -u _ZN4neko7drivers18current_load_epochEPFlvE
# Exact committed load identity for the named version-only control open.
KERNEL_LDFLAGS += -u _ZN4neko7drivers20published_load_epochEPFlvE
# Exact native scheduler retirement receipts for the existing CPU workers.
# No numeric TID join, user interface, or full RM producer admission.
KERNEL_LDFLAGS += -u _ZN4neko5sched14spawn_joinableEPKcPFvmEmRNS0_10WorkerJoinENS0_8PriorityE \
    -u _ZN4neko5sched12worker_ownedERKNS0_10WorkerJoinE -u _ZN4neko5sched17worker_is_currentERKNS0_10WorkerJoinE \
    -u _ZN4neko5sched20worker_diagnostic_idERKNS0_10WorkerJoinE -u _ZN4neko5sched8try_joinERNS0_10WorkerJoinE
# Integration-only private-user backing pin tests, not RM memory import.
KERNEL_LDFLAGS += -u _ZN4neko8user_pin24diagnostic_begin_currentEm -u _ZN4neko8user_pin15diagnostic_stepEm
# Actual private-current CPU lease only; no RM mapping/authority interface.
KERNEL_LDFLAGS += -u _ZN4neko8user_pin15acquire_currentEPKvmjNS0_6AccessERNS0_5LeaseE -u _ZN4neko8user_pin15inspect_currentEPKvNS0_5LeaseERNS0_4InfoE -u _ZN4neko8user_pin7releaseEPKvRNS0_5LeaseEPNS0_11ReleaseInfoE
# Actual typed private host-RAM arena lease; no generic VMM mutation or DMA grants.
KERNEL_LDFLAGS += -u _ZN4neko3vmm10nvidia_ram19diagnostic_rollbackEv -u _ZN4neko3vmm10nvidia_ram7acquireEPKvjRNS1_5LeaseE -u _ZN4neko3vmm10nvidia_ram7releaseEPKvRNS1_5LeaseE -u _ZN4neko3vmm10nvidia_ram8physicalEPKvNS1_5LeaseEjRm
# Exact read-only registered CPU-memory owner snapshots; the existing
# serialized caller is responsible for quiescence, not these queries.
KERNEL_LDFLAGS += -u _ZN4neko3vmm10nvidia_ram21consumer_records_idleEPKv -u _ZN4neko8user_pin21consumer_records_idleEPKv
# Actual constrained private CPU RAM, never a GPU DMA mapping or address grant.
KERNEL_LDFLAGS += -u _ZN4neko3pmm13low_ram_statsERNS0_11LowRamStatsE -u _ZN4neko3pmm18diagnostic_low_ramEv -u _ZN4neko3pmm20alloc_order_below_4gEj -u _ZN4neko3vmm10nvidia_ram16acquire_below_4gEPKvjRNS1_5LeaseE
ifneq ($(NVIDIA_FW_DIR),)
NV_FIRMWARE := $(addprefix $(NVIDIA_FW_DIR)/,gsp_ga10x.bin ucodes_ga10x.bin)
TEST_MEMORY := 512M
endif
NV_TEST := $(BUILD)/linux/nvtest
$(NV_TEST): tests/drivers/nvidia/nvtest.c drivers/nvidia/build.mk
	@mkdir -p $(@D)
	$(NEKO_CC) -O2 -Wall -DEXPECT_FW_MASK=$(if $(NV_FIRMWARE),3,0) -DNEKO_NV_FW_REJECTION=$(if $(NV_FW_REJECTION),$(NV_FW_REJECTION),0) $< -o $@

.PHONY: check-nvidia
check-nvidia: $(MOD)/nvidia.rm.o $(MOD)/nvidia.sys
	$(CC) -no-pie -Idrivers/nvidia tests/drivers/nvidia/chip.c $< -o $(MOD)/chip-test
	$(MOD)/chip-test
	cmp $(MOD)/nvidia.drv $(MOD)/nvidia.sys

NV_VERSION := 620.73.04
NV_SHA256 := 1397e8eff72bbaff1c2edd7a07fb7454912f2bb5629c2b047add3b7ed43bbac9
NV_CACHE := build/nvidia-src
NV_ROOT := $(NV_CACHE)/open-gpu-kernel-modules-$(NV_VERSION)
NV_RM := $(NV_ROOT)/src/nvidia
NV_ARCHIVE := $(NV_CACHE)/$(NV_VERSION).tar.gz
NV_LOCAL := $(abspath drivers/nvidia)
NEKO_MBEDTLS_ARCHIVE ?= $(abspath build/ports/src/mbedtls-3.6.2.tar.bz2)
DRIVER_LICENSES += $(MOD)/NVIDIA.COPYING $(MOD)/MBEDTLS.LICENSE

$(NEKO_MBEDTLS_ARCHIVE):
	@echo "Missing pinned mbedtls-3.6.2 archive; run ports/mbedtls.sh or set NEKO_MBEDTLS_ARCHIVE" >&2; false

$(NV_ARCHIVE):
	@mkdir -p $(@D)
	curl -fLSs --retry 3 https://codeload.github.com/NVIDIA/open-gpu-kernel-modules/tar.gz/refs/tags/$(NV_VERSION) -o $@.tmp
	echo '$(NV_SHA256)  $@.tmp' | sha256sum -c -
	mv $@.tmp $@

$(NV_ROOT)/.ready: $(NV_ARCHIVE) drivers/nvidia/build.mk
	echo '$(NV_SHA256)  $<' | sha256sum -c -
	tar -xzf $< -C $(NV_CACHE)
	touch $@

# Reference builds only. No Linux .ko is built or loaded into Nekotia.
.PHONY: audit-rm
audit-rm: $(NV_ROOT)/.ready $(MOD)/nvidia.port.o
	@mkdir -p $(BUILD)/audit
	$(MAKE) -C $(NV_RM) -f Makefile -f $(NV_LOCAL)/audit.mk NV_BUILD_HOST=nekotia OUTPUTDIR=_out/reference all audit-startup
	$(MAKE) -C $(NV_RM)-modeset NV_BUILD_HOST=nekotia OUTPUTDIR=_out/reference all
	@set -e; for obj in $(NV_RM)/_out/reference/startup.o $(NV_RM)/_out/reference/nv-kernel.o $(NV_RM)-modeset/_out/reference/nv-modeset-kernel.o; do \
		llvm-size "$$obj"; out=$(BUILD)/audit/$$(basename "$$obj").imports; \
		llvm-nm -u -j "$$obj" > "$$out"; LC_ALL=C sort -u -o "$$out" "$$out"; wc -l "$$out"; \
	done
	@set -e; export LC_ALL=C; out=$(BUILD)/audit; \
		for obj in $(MOD)/nvidia.port.o; do llvm-nm -g -j --defined-only "$$obj"; done > "$$out/adapter.symbols"; \
		sort -u -o "$$out/adapter.symbols" "$$out/adapter.symbols"; \
		comm -23 "$$out/startup.o.imports" "$$out/adapter.symbols" > "$$out/startup.remaining"; \
		wc -l "$$out/startup.remaining"; \
		for obj in $(MOD)/nvidia.port.o; do llvm-nm -u -j "$$obj"; done | sort -u > "$$out/adapter.imports"; \
		comm -23 "$$out/adapter.imports" "$$out/adapter.symbols" > "$$out/adapter.remaining"; \
		wc -l "$$out/adapter.remaining"

$(MOD)/NVIDIA.COPYING: $(NV_ROOT)/.ready
	@mkdir -p $(@D)
	cp $(NV_ROOT)/COPYING $@

$(MOD)/MBEDTLS.LICENSE: $(MOD)/nvidia.port.o
	cp $(NV_RM)/_out/neko/mbedtls-source/mbedtls-3.6.2/LICENSE $@

$(MOD)/nvidia.rm.o $(MOD)/nvidia.port.o &: $(NV_ROOT)/.ready drivers/nvidia/rm.mk $(NEKO_MBEDTLS_ARCHIVE) \
        drivers/nvidia/bridge.c drivers/nvidia/bridge.h drivers/nvidia/port.c drivers/nvidia/port.h \
        drivers/nvidia/gsp.c drivers/nvidia/pages.c drivers/nvidia/pages.h \
        drivers/nvidia/gpu_lock_patch.py drivers/nvidia/gpu_lock_boot.c drivers/nvidia/gpu_lock_boot.h \
        drivers/nvidia/rm_locks_boot_patch.py drivers/nvidia/rm_locks_boot.h \
        drivers/nvidia/rmapi_lock_patch.py drivers/nvidia/rmapi_lock_boot.c drivers/nvidia/rmapi_lock_boot.h \
        drivers/nvidia/rmapi_cache_patch.py drivers/nvidia/rmapi_cache_os.c drivers/nvidia/rmapi_cache_os.h \
        drivers/nvidia/server_boot_patch.py drivers/nvidia/server_boot.c drivers/nvidia/server_boot.h \
        drivers/nvidia/oplog_boot_patch.py drivers/nvidia/oplog_boot.c drivers/nvidia/oplog_boot.h \
        drivers/nvidia/system_export_patch.py drivers/nvidia/sys_export_cache_boot.c drivers/nvidia/sys_export_cache_boot.h \
        drivers/nvidia/sys_child_boot_patch.py drivers/nvidia/sys_child_boot.c drivers/nvidia/sys_child_boot.h \
        drivers/nvidia/gpumgr_child_patch.py drivers/nvidia/gpumgr_child_boot.c drivers/nvidia/gpumgr_child_boot.h \
        drivers/nvidia/fabric_child_patch.py drivers/nvidia/fabric_child_boot.c drivers/nvidia/fabric_child_boot.h \
        drivers/nvidia/rm_start.c drivers/nvidia/rm_start.h drivers/nvidia/native_init_patch.py drivers/nvidia/native_init_patch.h drivers/nvidia/rm_start_hal.c drivers/nvidia/rm_start_hal.h drivers/nvidia/pci.c drivers/nvidia/pci.h drivers/nvidia/gsp_stage.h \
        drivers/nvidia/mmio.c drivers/nvidia/mmio.h drivers/nvidia/bindata.h \
        drivers/nvidia/log.h drivers/nvidia/log_format.c drivers/nvidia/log_sink.c drivers/nvidia/log_boot.c \
        drivers/nvidia/registry_boot.c drivers/nvidia/registry_boot.h \
        drivers/nvidia/adapter_state.c drivers/nvidia/adapter_state.h drivers/nvidia/adapter_lifetime.h drivers/nvidia/dma_domain.h drivers/nvidia/dma_topology.h \
        drivers/nvidia/nvlink_os.c drivers/nvidia/nvlink_os_bridge.h drivers/nvidia/process_os.c drivers/nvidia/process_os.h drivers/nvidia/screen_os.c drivers/nvidia/screen_os.h drivers/nvidia/platform_os.c drivers/nvidia/platform_os.h \
        drivers/nvidia/cc_platform.c drivers/nvidia/cc_platform.h \
        drivers/nvidia/tdisp_platform.c drivers/nvidia/tdisp_platform.h \
        drivers/nvidia/caps_os.c drivers/nvidia/caps_os.h \
        drivers/nvidia/sys_platform.c drivers/nvidia/sys_platform.h \
        drivers/nvidia/rng_os.c drivers/nvidia/rng_os.h \
        drivers/nvidia/memory_stats_os.c drivers/nvidia/memory_stats_os.h \
        drivers/nvidia/acpi_namespace_os.c drivers/nvidia/acpi_namespace_os.h \
        drivers/nvidia/desktop_services_os.c drivers/nvidia/desktop_services_os.h \
        drivers/nvidia/mcfg_os.c drivers/nvidia/mcfg_os.h \
        drivers/nvidia/optional_platform_os.c drivers/nvidia/optional_platform_os.h \
        drivers/nvidia/trace_os.c drivers/nvidia/trace_os.h \
        drivers/nvidia/cache_os.c drivers/nvidia/cache_os.h \
        drivers/nvidia/device_facts_os.c drivers/nvidia/device_facts_os.h \
        drivers/nvidia/temp_file_os.c drivers/nvidia/temp_file_os.h \
        drivers/nvidia/rm_file_private.c drivers/nvidia/rm_file_private.h \
        drivers/nvidia/user_pages_os.c drivers/nvidia/user_pages_os.h \
        drivers/nvidia/spdm_os.c drivers/nvidia/spdm_os.h drivers/nvidia/spdm_x509_os.c drivers/nvidia/spdm_x509_os.h drivers/nvidia/spdm_x509_public_test.h drivers/nvidia/spdm_public_verify_test.h drivers/nvidia/spdm_os_config.h drivers/nvidia/mbedtls.mk drivers/nvidia/file_state.h
	@mkdir -p $(@D)
	$(MAKE) -C $(NV_RM) -f Makefile -f $(NV_LOCAL)/rm.mk NV_BUILD_HOST=nekotia \
		NEKO_NV=$(NV_LOCAL) NEKO_MBEDTLS_ARCHIVE=$(NEKO_MBEDTLS_ARCHIVE) OUTPUTDIR=_out/neko _out/neko/probe.o _out/neko/neko-runtime.o
	cp $(NV_RM)/_out/neko/probe.o $(MOD)/nvidia.rm.o
	cp $(NV_RM)/_out/neko/neko-runtime.o $(MOD)/nvidia.port.o

$(MOD)/nvidia.os.o: drivers/nvidia/os.cpp drivers/nvidia/port.h drivers/nvidia/rm_work_os.hpp drivers/nvidia/worker_join.h runtime/include/neko/sched.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.pages.o: drivers/nvidia/pages.cpp drivers/nvidia/pages.h runtime/include/neko/memory.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.pci.o: drivers/nvidia/pci.cpp drivers/nvidia/pci.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.irq.o: drivers/nvidia/irq.cpp drivers/nvidia/irq.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.mmio.o: drivers/nvidia/mmio.cpp drivers/nvidia/mmio.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.file_state.o: drivers/nvidia/file_state.cpp drivers/nvidia/file_state.h drivers/nvidia/process_os.h drivers/nvidia/rm_file_private.h drivers/nvidia/rm_start.h drivers/nvidia/port.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.dma_topology.o: drivers/nvidia/dma_topology.cpp drivers/nvidia/dma_topology.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.process_os.o: drivers/nvidia/process_os.cpp drivers/nvidia/process_os.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.screen.o: drivers/nvidia/screen_os.cpp drivers/nvidia/screen_os.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.platform_os.o: drivers/nvidia/platform_os.cpp drivers/nvidia/platform_os.h $(GEN_CPP) drivers/nvidia/worker_join.h runtime/include/neko/sched.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.cc_platform.o: drivers/nvidia/cc_platform.cpp drivers/nvidia/cc_platform.h runtime/include/neko/cc_platform.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.caps_os.o: drivers/nvidia/caps_os.cpp drivers/nvidia/caps_os.h runtime/include/neko/vfs.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.sys_platform.o: drivers/nvidia/sys_platform.cpp drivers/nvidia/sys_platform.h runtime/include/neko/system_facts.hpp runtime/include/neko/pci.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.rng_os.o: drivers/nvidia/rng_os.cpp drivers/nvidia/rng_os.h runtime/include/neko/cc_platform.hpp runtime/include/neko/firmware_boot.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.acpi_namespace_os.o: drivers/nvidia/acpi_namespace_os.cpp drivers/nvidia/acpi_namespace_os.h runtime/include/neko/acpi_namespace.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.temp_file_os.o: drivers/nvidia/temp_file_os.cpp drivers/nvidia/temp_file_os.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.user_pages.o: drivers/nvidia/user_pages_os.cpp drivers/nvidia/user_pages_os.h runtime/include/neko/user_pin.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.desktop_services.o: drivers/nvidia/desktop_services_os.cpp drivers/nvidia/desktop_services_os.h runtime/include/neko/driver_services.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.mcfg_os.o: drivers/nvidia/mcfg_os.cpp drivers/nvidia/mcfg_os.h runtime/include/neko/acpi_mcfg.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.pci_route_os.o: drivers/nvidia/pci_route_os.cpp drivers/nvidia/pci_route_os.h runtime/include/neko/pci.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.rm_file_private.o: drivers/nvidia/rm_file_private.cpp drivers/nvidia/rm_file_private.h runtime/include/neko/vfs.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.rm_timer_os.o: drivers/nvidia/rm_timer_os.cpp drivers/nvidia/rm_timer_os.h runtime/include/neko/sched.hpp drivers/nvidia/worker_join.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.o: drivers/nvidia/module.cpp drivers/nvidia/pages.h drivers/nvidia/gpu_lock_boot.h drivers/nvidia/rm_locks_boot.h drivers/nvidia/rmapi_lock_boot.h drivers/nvidia/rmapi_cache_os.h drivers/nvidia/server_boot.h drivers/nvidia/oplog_boot.h drivers/nvidia/sys_export_cache_boot.h drivers/nvidia/sys_child_boot.h drivers/nvidia/gpumgr_child_boot.h drivers/nvidia/fabric_child_boot.h drivers/nvidia/tdisp_platform.h drivers/nvidia/rm_timer_os.h drivers/nvidia/rm_file_private.h drivers/nvidia/pci_route_os.h drivers/nvidia/desktop_services_os.h drivers/nvidia/mcfg_os.h drivers/nvidia/user_pages_os.h runtime/include/neko/user_pin.hpp runtime/include/neko/per_open_ram_fixture.hpp runtime/include/neko/capability.hpp drivers/nvidia/temp_file_os.h drivers/nvidia/device_facts_os.h drivers/nvidia/cache_os.h drivers/nvidia/trace_os.h drivers/nvidia/optional_platform_os.h drivers/nvidia/acpi_namespace_os.h drivers/nvidia/memory_stats_os.h drivers/nvidia/rng_os.h drivers/nvidia/sys_platform.h drivers/nvidia/caps_os.h drivers/nvidia/cc_platform.h drivers/nvidia/bridge.h drivers/nvidia/rm_start.h drivers/nvidia/native_init_patch.h drivers/nvidia/rm_start_hal.h drivers/nvidia/pci.h drivers/nvidia/irq.h drivers/nvidia/gsp_stage.h drivers/nvidia/mmio.h drivers/nvidia/bindata.h drivers/nvidia/log.h drivers/nvidia/registry_boot.h drivers/nvidia/adapter_state.h drivers/nvidia/adapter_lifetime.h drivers/nvidia/dma_domain.h drivers/nvidia/nvlink_os_bridge.h drivers/nvidia/file_state.h drivers/nvidia/spdm_os.h drivers/nvidia/spdm_x509_os.h drivers/nvidia/dma_topology.h drivers/nvidia/process_os.h drivers/nvidia/screen_os.h drivers/nvidia/platform_os.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.adapter_lifetime.o: drivers/nvidia/adapter_lifetime.cpp drivers/nvidia/adapter_lifetime.h drivers/nvidia/bridge.h drivers/nvidia/port.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/nvidia.fw.o: drivers/nvidia/firmware.cpp drivers/nvidia/bridge.h drivers/nvidia/port.h drivers/nvidia/adapter_lifetime.h
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -I$(MONO) -c $< -o $@

NV_DRIVER_OBJECTS := $(addprefix $(MOD)/,nvidia.o nvidia.fw.o nvidia.adapter_lifetime.o nvidia.port.o nvidia.os.o nvidia.pages.o nvidia.pci.o nvidia.irq.o nvidia.mmio.o nvidia.file_state.o nvidia.dma_topology.o nvidia.process_os.o nvidia.screen.o nvidia.platform_os.o nvidia.cc_platform.o nvidia.caps_os.o nvidia.sys_platform.o nvidia.rng_os.o nvidia.acpi_namespace_os.o nvidia.temp_file_os.o nvidia.user_pages.o nvidia.mcfg_os.o nvidia.desktop_services.o nvidia.pci_route_os.o nvidia.rm_file_private.o nvidia.rm_timer_os.o)
$(MOD)/nvidia.prelink $(MOD)/nvidia.drv: $(NV_DRIVER_OBJECTS)

# Build an intentionally non-shippable full vendor closure, with the same
# native compiler flags as rm.mk and an isolated object directory. Disable
# vendor-relative dependency files here so the outer Makefile won't discover
# them under its own BUILD tree. Compare to the exact objects/links used by the
# signed release, and retain the failed combined-link diagnostics if any.
NV_NATIVE_AUDIT := $(abspath $(BUILD)/audit/native)
NV_NATIVE_VENDOR := $(NV_NATIVE_AUDIT)/vendor-objects
# Full-RM queue transport deliberately excluded from NV_DRIVER_OBJECTS and
# the shipped C aggregate. Only the real non-shippable raw closure consumes
# these objects, with additional lifecycle roots in a distinct measurement.
NV_RAW_ONLY_WORK := $(NV_NATIVE_VENDOR)/rm_work_os.o $(NV_NATIVE_AUDIT)/nvidia.rm_work_os.o
NV_RAW_ONLY_USER_PAGES := $(NV_NATIVE_VENDOR)/user_pages_os.o
NV_RAW_ONLY_TDISP := $(NV_NATIVE_VENDOR)/tdisp_platform.o
# Checked mandatory OS registry-init status; full startup still unexecuted.
NV_RAW_ONLY_OSINIT := $(NV_NATIVE_VENDOR)/osinit-registry-native.o
NV_RAW_WORK_ROOTS := os_queue_work_item os_flush_work_queue os_is_queue_flush_ongoing \
    neko_nv_rm_execute_deferred neko_nv_rm_work_activate_after_init \
    neko_nv_rm_work_drain_before_shutdown neko_nv_rm_work_shutdown_complete \
    neko_nv_rm_work_attach neko_nv_rm_work_detach

$(NV_NATIVE_AUDIT)/nvidia.rm_work_os.o: drivers/nvidia/rm_work_os.cpp drivers/nvidia/rm_work_os.h drivers/nvidia/rm_work_os.hpp drivers/nvidia/port.h drivers/nvidia/worker_join.h runtime/include/neko/sched.hpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

# Original adapter C objects prior to the release links' section GC. Keep
# these separate from vendor source units and from actual retained exports.
NV_RAW_ADAPTERS := $(addprefix $(NV_RM)/_out/neko/,bridge.o osapi-native.o kernel-gsp-native.o nvlog-printf-native.o nvlog-native.o os-stubs-native.o mcfg_os.o nvassert-early.o log_format.o log_sink.o port.o port-core-native.o pages.o gsp.o rm_start.o gpu-lock-native.o rm-locks-native.o gpu_lock_boot.o tls-native.o thread-state-native.o rm_start_hal.o log_boot.o registry_boot.o registry-native.o rmapi-lock-native.o rmapi_lock_boot.o rmapi-cache-native.o rmapi_cache_os.o rs-server-native.o sharing-native.o server_boot.o oplog-native.o oplog_boot.o system-export-native.o sys_export_cache_boot.o g-platform-native.o g-carveout-native.o carveout-native.o sys_child_boot.o g-gpumgr-native.o gpumgr_child_boot.o g-fabric-native.o fabric-native.o fabric_child_boot.o pci.o mmio.o adapter_state.o nvlink_os.o process_os.o screen_os.o platform_os.o cc_platform.o caps_os.o sys_platform.o rng_os.o memory_stats_os.o acpi_namespace_os.o desktop_services_os.o optional_platform_os.o trace_os.o cache_os.o device_facts_os.o temp_file_os.o rm_file_private.o user-pages-diag.o tdisp-platform-diag.o spdm_os.o spdm_x509_os.o mbedtls-aes.o mbedtls-block_cipher.o mbedtls-gcm.o mbedtls-md.o mbedtls-sha256.o mbedtls-sha512.o mbedtls-hkdf.o mbedtls-constant_time.o mbedtls-platform_util.o mbedtls-asn1parse.o mbedtls-base64.o mbedtls-asn1write.o mbedtls-x509.o mbedtls-x509_crt.o mbedtls-oid.o mbedtls-pk.o mbedtls-pkparse.o mbedtls-pk_wrap.o mbedtls-pk_ecc.o mbedtls-bignum.o mbedtls-bignum_core.o mbedtls-bignum_mod.o mbedtls-bignum_mod_raw.o mbedtls-rsa.o mbedtls-rsa_alt_helpers.o mbedtls-ecp.o mbedtls-ecp_curves.o mbedtls-ecp_curves_new.o mbedtls-ecdsa.o mbedtls-ecdh.o)
.PHONY: audit-native-rm
audit-native-rm: $(MOD)/nvidia.sys $(MOD)/nvidia.prelink $(NV_ROOT)/.ready $(NV_NATIVE_AUDIT)/nvidia.rm_work_os.o
	@mkdir -p $(NV_NATIVE_VENDOR)
	$(MAKE) -C $(NV_RM) -f Makefile -f $(NV_LOCAL)/audit_native.mk NV_BUILD_HOST=nekotia \
		NEKO_NV=$(NV_LOCAL) NV_AUTO_DEPEND=0 OUTPUTDIR=$(NV_NATIVE_VENDOR) OUTPUTDIR_ABSOLUTE=$(NV_NATIVE_VENDOR) audit-native-startup
	python3 -I drivers/nvidia/native_init_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/native-init-src --verify
	python3 -I drivers/nvidia/gpu_lock_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/gpu-lock-src --verify
	python3 -I drivers/nvidia/rm_locks_boot_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/rm-locks-src --verify
	python3 -I drivers/nvidia/rmapi_lock_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/rmapi-lock-src --verify
	python3 -I drivers/nvidia/rmapi_cache_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/rmapi-cache-src --verify
	python3 -I drivers/nvidia/server_boot_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/server-boot-src --verify
	python3 -I drivers/nvidia/oplog_boot_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/oplog-boot-src --verify
	python3 -I drivers/nvidia/system_export_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/system-export-src --verify
	python3 -I drivers/nvidia/sys_child_boot_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/sys-child-src --verify
	python3 -I drivers/nvidia/gpumgr_child_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/gpumgr-child-src --verify
	python3 -I drivers/nvidia/fabric_child_patch.py --source $(NV_RM) --out $(NV_RM)/_out/neko/fabric-child-src --verify
	python3 -I drivers/nvidia/osinit_registry_patch.py --source $(NV_RM) --out $(NV_NATIVE_VENDOR)/osinit-registry-src --verify
	python3 -I drivers/nvidia/native_audit.py --self-test
	python3 -I drivers/nvidia/native_audit.py --ld $(LD) --out $(NV_NATIVE_AUDIT) \
		--vendor $(NV_NATIVE_VENDOR)/startup-native.audit.o --vendor-manifest $(NV_NATIVE_VENDOR)/vendor-native.objects \
		--source-dir $(NV_LOCAL) --native-init-manifest $(NV_RM)/_out/neko/native-init-src/manifest.json --gpu-lock-manifest $(NV_RM)/_out/neko/gpu-lock-src/manifest.json --rm-locks-manifest $(NV_RM)/_out/neko/rm-locks-src/manifest.json --rmapi-lock-manifest $(NV_RM)/_out/neko/rmapi-lock-src/manifest.json --rmapi-cache-manifest $(NV_RM)/_out/neko/rmapi-cache-src/rmapi-cache-native.json --server-boot-manifest $(NV_RM)/_out/neko/server-boot-src/manifest.json --oplog-boot-manifest $(NV_RM)/_out/neko/oplog-boot-src/manifest.json --system-export-manifest $(NV_RM)/_out/neko/system-export-src/manifest.json --sys-child-manifest $(NV_RM)/_out/neko/sys-child-src/manifest.json --gpumgr-child-manifest $(NV_RM)/_out/neko/gpumgr-child-src/manifest.json --fabric-child-manifest $(NV_RM)/_out/neko/fabric-child-src/manifest.json --osinit-registry-manifest $(NV_NATIVE_VENDOR)/osinit-registry-src/manifest.json --prelink $(MOD)/nvidia.prelink \
		--final $(MOD)/nvidia.elf --kernel-ld $(MOD)/kernel.ld \
		$(foreach obj,$(NV_RAW_ADAPTERS),--raw-provider $(obj)) \
		$(foreach obj,$(NV_RAW_ONLY_WORK) $(NV_RAW_ONLY_USER_PAGES) $(NV_RAW_ONLY_TDISP) $(NV_RAW_ONLY_OSINIT),--raw-only-provider $(obj)) \
		$(foreach root,$(NV_RAW_WORK_ROOTS),--raw-extra-root $(root)) --device-path-audit $(NV_DRIVER_OBJECTS)

# Both artifacts are signed NEKOSYS1 modules. The boot catalog uses the Unix .drv name.
$(MOD)/nvidia.sys: $(MOD)/nvidia.drv $(MOD)/NVIDIA.COPYING $(MOD)/MBEDTLS.LICENSE
	cp $< $@
endif
