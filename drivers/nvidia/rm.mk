# Included after NVIDIA's src/nvidia/Makefile, with paths relative to that directory.
# Keep individual sections until link time so we can port one RM entry point at a time.
CFLAGS += -I. -fno-asynchronous-unwind-tables -fno-unwind-tables
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/bridge.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/log_format.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/log_sink.c))
$(OUTPUTDIR)/bridge.o $(OUTPUTDIR)/log_sink.o: $(NEKO_NV)/adapter_lifetime.h $(NEKO_NV)/bridge.h

# Original upstream units with tightly scoped visibility/name adaptation.
# Preserve actual static helper functions and globalize ONLY their fixed names
# in generated output copies. Do not touch the pinned source or standard
# vendor objects. No duplicate-definition flags or stripped checks.
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,arch/nvalloc/unix/src/osapi.c,$(OUTPUTDIR)/osapi-keep.o))
$(OUTPUTDIR)/osapi-keep.o: CFLAGS += -fkeep-static-functions
$(OUTPUTDIR)/osapi-native.o: $(OUTPUTDIR)/osapi-keep.o $(NEKO_NV)/rm.mk
	llvm-nm --defined-only $< | grep -Eq ' [tT] RmPerformVersionCheck$$'
	llvm-objcopy --globalize-symbol=RmPerformVersionCheck $< $@
	llvm-nm --defined-only $@ | grep -Eq ' T RmPerformVersionCheck$$'

$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,src/kernel/gpu/gsp/kernel_gsp.c,$(OUTPUTDIR)/kernel-gsp-keep.o))
$(OUTPUTDIR)/kernel-gsp-keep.o: CFLAGS += -fkeep-static-functions
$(OUTPUTDIR)/kernel-gsp-native.o: $(OUTPUTDIR)/kernel-gsp-keep.o $(NEKO_NV)/rm.mk
	llvm-nm --defined-only $< | grep -Eq ' [tT] _kgspFwContainerGetSection$$'
	llvm-nm --defined-only $< | grep -Eq ' [tT] _kgspFwContainerVerifyVersion$$'
	llvm-objcopy --globalize-symbol=_kgspFwContainerGetSection --globalize-symbol=_kgspFwContainerVerifyVersion $< $@
	llvm-nm --defined-only $@ | grep -Eq ' T _kgspFwContainerGetSection$$'
	llvm-nm --defined-only $@ | grep -Eq ' T _kgspFwContainerVerifyVersion$$'

# Exactly the version-pinned open vendor startup-library and table derivatives.
# Generate into selected output only, never modify the verified source.
NEKO_INIT_SRC := $(OUTPUTDIR)/native-init-src
NEKO_NATIVE_DRAIN_EVIDENCE := src/kernel/platform/cpu.c src/kernel/os/os_init.c \
    src/kernel/core/system.c inc/kernel/core/thread_state.h generated/g_system_nvoc.h \
    inc/libraries/containers/map.h src/libraries/containers/map.c
NEKO_NATIVE_PROBE_RETIREMENT_EVIDENCE := inc/libraries/tls/tls.h inc/libraries/nvlog/nvlog.h \
    ../common/inc/nvlog_defs.h
$(NEKO_INIT_SRC)/core.c $(NEKO_INIT_SRC)/tls.c $(NEKO_INIT_SRC)/thread_state.c $(NEKO_INIT_SRC)/nvlog.c $(NEKO_INIT_SRC)/nvlog_printf.c $(NEKO_INIT_SRC)/os_stubs.c $(NEKO_INIT_SRC)/registry.c $(NEKO_INIT_SRC)/manifest.json &: $(NEKO_NV)/native_init_patch.py $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/mcfg_os.h $(NEKO_NV)/registry_boot.h src/libraries/nvport/core/core.c src/libraries/tls/tls.c src/kernel/core/thread_state.c src/kernel/diagnostics/nvlog.c src/kernel/diagnostics/nvlog_printf.c src/kernel/os/os_stubs.c arch/nvalloc/unix/src/registry.c $(NEKO_NATIVE_DRAIN_EVIDENCE) $(NEKO_NATIVE_PROBE_RETIREMENT_EVIDENCE)
	python3 -I $(NEKO_NV)/native_init_patch.py --source $(CURDIR) --out $(NEKO_INIT_SRC)

$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/nvlog.c,$(OUTPUTDIR)/nvlog-native.o))
$(OUTPUTDIR)/nvlog-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/nvlog-native.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/native_init_patch.h
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/os_stubs.c,$(OUTPUTDIR)/os-stubs-native.o))
$(OUTPUTDIR)/os-stubs-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/os-stubs-native.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/mcfg_os.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/mcfg_os.c))
$(OUTPUTDIR)/mcfg_os.o: $(NEKO_NV)/mcfg_os.h
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/nvlog_printf.c,$(OUTPUTDIR)/nvlog-printf-keep.o))
$(OUTPUTDIR)/nvlog-printf-keep.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/native_init_patch.h
$(OUTPUTDIR)/nvlog-printf-keep.o: CFLAGS += -I$(NEKO_NV) -DnvDbg_Printf=neko_nv_vendor_dbg_printf -DnvDbg_vPrintf=neko_nv_vendor_dbg_vprintf
# Expose exactly the actual vendor private debug-lock state inside the
# native aggregate for read-only lifetime verification. Its sole writers
# remain the pinned native-corrected nvDbgInit and original nvDbgDestroy.
$(OUTPUTDIR)/nvlog-printf-native.o: $(OUTPUTDIR)/nvlog-printf-keep.o $(NEKO_NV)/rm.mk
	llvm-nm --defined-only $< | grep -Eq ' [bBdD] _nv_dbg_lock$$'
	llvm-objcopy --globalize-symbol=_nv_dbg_lock --redefine-sym=_nv_dbg_lock=neko_nv_vendor_debug_lock $< $@
	llvm-nm --defined-only $@ | grep -Eq ' [BD] neko_nv_vendor_debug_lock$$'

# Native release is deliberately pre-OBJSYS, so assertions use an attributed
# early journal rather than executing upstream RCDB/GPU-probe paths. The full
# raw audit retains ordinary nvassert.o and journal.o exactly once instead.
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,src/libraries/utils/nvassert.c,$(OUTPUTDIR)/nvassert-early.o))
$(OUTPUTDIR)/nvassert-early.o: CFLAGS += -DrcdbRmAssert=neko_nv_early_rcdb_assert -DrcdbRmAssertStatus=neko_nv_early_rcdb_assert_status

# Same native source inputs serve the host probe subset and the single
# shippable C aggregate. The host probe is not linked into the image.
NV_PROBE_INPUTS := $(addprefix $(OUTPUTDIR)/,bridge.o osapi-native.o hal_mgr.o log_format.o log_sink.o gpu_mgr.o os-hypervisor.o)
NV_PROBE_ROOTS := -u nv_printf -u nv_vprintf -u nv_dev_printf -u nv_dev_vprintf -u os_snprintf -u os_vsnprintf -u os_log_error -u os_dbg_set_level -u neko_nv_match -u neko_nv_chip -u neko_nv_version_check -u nv_get_firmware -u nv_put_firmware -u neko_nv_verify_ga10x -u neko_nv_version -u neko_nv_boot_offset

$(OUTPUTDIR)/probe.o: $(NV_PROBE_INPUTS) $(NEKO_NV)/rm.mk
	$(LD) -r --gc-sections $(NV_PROBE_ROOTS) -o $@ $(filter %.o,$^)
	llvm-objcopy --strip-unneeded $@

# The Linux build refers to external retpoline symbols. Generate inline thunks
# for the freestanding driver so no Linux kernel helper is required.
CFLAGS += -fcf-protection=none -mindirect-branch=thunk-inline
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/core.c,$(OUTPUTDIR)/port-core-native.o))
$(OUTPUTDIR)/port-core-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/port-core-native.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/native_init_patch.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/port.c))
$(OUTPUTDIR)/port.o: $(NEKO_NV)/native_init_patch.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/pages.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/gsp.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rm_start.c))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/tls.c,$(OUTPUTDIR)/tls-native.o))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/thread_state.c,$(OUTPUTDIR)/thread-state-native.o))
$(OUTPUTDIR)/tls-native.o $(OUTPUTDIR)/thread-state-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/tls-native.o $(OUTPUTDIR)/thread-state-native.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rmapi_lock_boot.h $(NEKO_NV)/port.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/rm_start.o $(OUTPUTDIR)/log_boot.o: $(NEKO_NV)/native_init_patch.h
$(OUTPUTDIR)/rm_start.o: $(NEKO_NV)/platform_os.h
# Exact genuine global GPU-lock registry lifecycle derivative. Separate
# source manifest, never alter the pinned original or add a fake GPU owner.
NEKO_GPU_LOCK_SRC := $(OUTPUTDIR)/gpu-lock-src
$(NEKO_GPU_LOCK_SRC)/locks.c $(NEKO_GPU_LOCK_SRC)/manifest.json &: $(NEKO_NV)/gpu_lock_patch.py $(NEKO_NV)/gpu_lock_boot.h src/kernel/core/locks.c
	python3 -I $(NEKO_NV)/gpu_lock_patch.py --source $(CURDIR) --out $(NEKO_GPU_LOCK_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_GPU_LOCK_SRC)/locks.c,$(OUTPUTDIR)/gpu-lock-native.o))
$(OUTPUTDIR)/gpu-lock-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/gpu-lock-native.o: $(NEKO_GPU_LOCK_SRC)/manifest.json $(NEKO_NV)/gpu_lock_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/gpu_lock_boot.c))
$(OUTPUTDIR)/gpu_lock_boot.o: $(NEKO_NV)/gpu_lock_boot.h $(NEKO_NV)/rm_locks_boot.h $(NEKO_NV)/rm_start.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/port.h $(NEKO_NV)/log.h $(NEKO_NV)/bridge.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/gpu_lock_boot.h
# Actual native outer RM locks wrapper (legacy macros do not evaluate an
# OBJSYS in this pinned basic model). One original source alternative.
NEKO_RM_LOCKS_SRC := $(OUTPUTDIR)/rm-locks-src
$(NEKO_RM_LOCKS_SRC)/locks_common.c $(NEKO_RM_LOCKS_SRC)/manifest.json &: $(NEKO_NV)/rm_locks_boot_patch.py $(NEKO_NV)/rm_locks_boot.h $(NEKO_NV)/gpu_lock_boot.h src/kernel/core/locks_common.c generated/g_os_nvoc.h inc/kernel/core/locks.h
	python3 -I $(NEKO_NV)/rm_locks_boot_patch.py --source $(CURDIR) --out $(NEKO_RM_LOCKS_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_RM_LOCKS_SRC)/locks_common.c,$(OUTPUTDIR)/rm-locks-native.o))
$(OUTPUTDIR)/rm-locks-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/core
$(OUTPUTDIR)/rm-locks-native.o: $(NEKO_RM_LOCKS_SRC)/manifest.json $(NEKO_NV)/rm_locks_boot.h $(NEKO_NV)/gpu_lock_boot.h $(NEKO_NV)/platform_os.h
$(OUTPUTDIR)/rm_start.o: $(NEKO_NV)/rm_start.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rm_start_hal.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/log_boot.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/registry_boot.c))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_INIT_SRC)/registry.c,$(OUTPUTDIR)/registry-native.o))
$(OUTPUTDIR)/registry-native.o: CFLAGS += -I$(NEKO_NV)
$(OUTPUTDIR)/registry-native.o: $(NEKO_INIT_SRC)/manifest.json $(NEKO_NV)/registry_boot.h
$(OUTPUTDIR)/registry_boot.o: $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/registry_boot.h
# Actual independently hash-bound RM API lock constructor/teardown.
NEKO_RMAPI_LOCK_SRC := $(OUTPUTDIR)/rmapi-lock-src
NEKO_RMAPI_LOCK_EVIDENCE := \
    src/libraries/tls/tls.c inc/kernel/core/printf.h inc/kernel/core/locks.h \
    src/kernel/core/system.c src/libraries/resserv/src/rs_server.c \
    src/kernel/rmapi/alloc_free.c src/kernel/rmapi/client.c \
    generated/g_client_nvoc.h generated/g_system_nvoc.h generated/g_gpu_mgr_nvoc.h \
    src/kernel/gpu_mgr/gpu_mgr.c src/kernel/core/locks.c src/kernel/core/thread_state.c \
    src/libraries/containers/list.c src/libraries/containers/multimap.c src/libraries/containers/map.c \
    inc/libraries/containers/list.h inc/libraries/containers/multimap.h inc/libraries/containers/map.h \
    src/kernel/rmapi/resource_desc.c src/kernel/rmapi/resource_list.h src/kernel/rmapi/rmapi_cache.c
$(NEKO_RMAPI_LOCK_SRC)/rmapi.c $(NEKO_RMAPI_LOCK_SRC)/manifest.json &: $(NEKO_NV)/rmapi_lock_patch.py $(NEKO_NV)/rmapi_lock_boot.h src/kernel/rmapi/rmapi.c $(NEKO_RMAPI_LOCK_EVIDENCE)
	python3 -I $(NEKO_NV)/rmapi_lock_patch.py --source $(CURDIR) --out $(NEKO_RMAPI_LOCK_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_RMAPI_LOCK_SRC)/rmapi.c,$(OUTPUTDIR)/rmapi-lock-native.o))
# The genuine unit includes its source-local entry_points/resource_desc headers.
$(OUTPUTDIR)/rmapi-lock-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/rmapi
$(OUTPUTDIR)/rmapi-lock-native.o: $(NEKO_RMAPI_LOCK_SRC)/manifest.json $(NEKO_NV)/rmapi_lock_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/port.h $(NEKO_NV)/rmapi_cache_os.h $(NEKO_NV)/server_boot.h $(NEKO_NV)/gpu_lock_boot.h $(NEKO_NV)/rm_locks_boot.h $(NEKO_NV)/platform_os.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rmapi_lock_boot.c))
$(OUTPUTDIR)/rmapi_lock_boot.o: $(NEKO_NV)/rmapi_lock_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/rmapi_lock_boot.h
# Actual independently hash-bound RMAPI control-cache constructor/teardown.
NEKO_RMAPI_CACHE_SRC := $(OUTPUTDIR)/rmapi-cache-src
$(NEKO_RMAPI_CACHE_SRC)/rmapi-cache-native.c $(NEKO_RMAPI_CACHE_SRC)/rmapi-cache-native.json &: $(NEKO_NV)/rmapi_cache_patch.py $(NEKO_NV)/rmapi_cache_os.h src/kernel/rmapi/rmapi_cache.c src/kernel/os/os_init.c src/kernel/platform/nbsi/nbsi_osrg.c src/kernel/platform/nbsi/nbsi_init.c
	python3 -I $(NEKO_NV)/rmapi_cache_patch.py --source $(CURDIR) --out $(NEKO_RMAPI_CACHE_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_RMAPI_CACHE_SRC)/rmapi-cache-native.c,$(OUTPUTDIR)/rmapi-cache-native.o))
$(OUTPUTDIR)/rmapi-cache-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/rmapi
$(OUTPUTDIR)/rmapi-cache-native.o: $(NEKO_RMAPI_CACHE_SRC)/rmapi-cache-native.json $(NEKO_NV)/rmapi_cache_os.h $(NEKO_NV)/platform_os.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rmapi_cache_os.c))
$(OUTPUTDIR)/rmapi_cache_os.o: $(NEKO_NV)/rmapi_cache_os.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/rmapi_cache_os.h
# Actual native resource-server storage/policy constructor derivatives.
# Only the verified private empty storage path is retained in the signed
# probe. Full server/client/catalog operations remain in raw audit only.
NEKO_SERVER_BOOT_SRC := $(OUTPUTDIR)/server-boot-src
$(NEKO_SERVER_BOOT_SRC)/rs_server.c $(NEKO_SERVER_BOOT_SRC)/sharing.c $(NEKO_SERVER_BOOT_SRC)/manifest.json &: $(NEKO_NV)/server_boot_patch.py $(NEKO_NV)/server_boot.h src/libraries/resserv/src/rs_server.c src/kernel/rmapi/sharing.c src/libraries/containers/list.c
	python3 -I $(NEKO_NV)/server_boot_patch.py --source $(CURDIR) --out $(NEKO_SERVER_BOOT_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SERVER_BOOT_SRC)/rs_server.c,$(OUTPUTDIR)/rs-server-native.o))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SERVER_BOOT_SRC)/sharing.c,$(OUTPUTDIR)/sharing-native.o))
$(OUTPUTDIR)/rs-server-native.o $(OUTPUTDIR)/sharing-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/rmapi -I$(CURDIR)/src/libraries/resserv/src
$(OUTPUTDIR)/rs-server-native.o $(OUTPUTDIR)/sharing-native.o: $(NEKO_SERVER_BOOT_SRC)/manifest.json $(NEKO_NV)/server_boot.h $(NEKO_NV)/port.h $(NEKO_NV)/platform_os.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/server_boot.c))
$(OUTPUTDIR)/server_boot.o: $(NEKO_NV)/server_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/server_boot.h
# Actual pinned operational-event-log singleton's empty storage only.
# Real append, binding and delivery paths belong exclusively to raw RM.
NEKO_OPLOG_BOOT_SRC := $(OUTPUTDIR)/oplog-boot-src
$(NEKO_OPLOG_BOOT_SRC)/op_event_log.c $(NEKO_OPLOG_BOOT_SRC)/manifest.json &: $(NEKO_NV)/oplog_boot_patch.py $(NEKO_NV)/oplog_boot.h src/kernel/diagnostics/op_event_log.c
	python3 -I $(NEKO_NV)/oplog_boot_patch.py --source $(CURDIR) --out $(NEKO_OPLOG_BOOT_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_OPLOG_BOOT_SRC)/op_event_log.c,$(OUTPUTDIR)/oplog-native.o))
$(OUTPUTDIR)/oplog-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/diagnostics
$(OUTPUTDIR)/oplog-native.o: $(NEKO_OPLOG_BOOT_SRC)/manifest.json $(NEKO_NV)/oplog_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/oplog_boot.c))
$(OUTPUTDIR)/oplog_boot.o: $(NEKO_NV)/oplog_boot.h $(NEKO_NV)/server_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/oplog_boot.h
# Single actual system.c derivative, including the existing genuine g_pSys
# symbol. Only the private typed empty cache lifecycle is signed-retained.
NEKO_SYSTEM_EXPORT_SRC := $(OUTPUTDIR)/system-export-src
NEKO_SYSTEM_EXPORT_EVIDENCE := \
    generated/g_system_nvoc.h generated/g_system_nvoc.c src/libraries/containers/multimap.c \
    src/libraries/containers/map.c src/kernel/mem_mgr/mem_export.c generated/g_object_nvoc.c \
    src/libraries/nvoc/src/runtime.c inc/kernel/diagnostics/tracer.h arch/nvalloc/unix/src/os.c \
    arch/nvalloc/unix/include/nv.h ../../kernel-open/common/inc/nv.h src/libraries/tls/tls.c \
    src/kernel/diagnostics/nvlog.c inc/libraries/nvlog/nvlog.h src/kernel/platform/cpu.c \
    src/kernel/os/os_init.c inc/kernel/core/thread_state.h src/kernel/rmapi/rmapi_finn.c \
    src/kernel/rmapi/client_resource.c src/libraries/resserv/src/rs_resource.c \
    inc/kernel/rmapi/client_resource.h inc/libraries/containers/map.h src/kernel/rmapi/rmapi.c \
    src/kernel/rmapi/alloc_free.c src/kernel/rmapi/client.c src/kernel/rmapi/param_copy.c \
    src/kernel/rmapi/entry_points.h src/kernel/rmapi/resource_list.h \
    src/libraries/resserv/src/rs_server.c src/libraries/resserv/src/rs_client.c \
    generated/g_rs_server_nvoc.h generated/g_rs_client_nvoc.h generated/g_rs_resource_nvoc.h \
    generated/g_client_nvoc.h generated/g_client_resource_nvoc.h generated/g_resserv_nvoc.h \
    src/kernel/diagnostics/op_event_log.c src/kernel/core/thread_state.c src/kernel/core/locks_common.c \
    src/kernel/core/locks.c arch/nvalloc/unix/src/osinit.c arch/nvalloc/unix/src/registry.c \
    arch/nvalloc/unix/include/osapi.h src/libraries/containers/list.c inc/libraries/containers/list.h \
    inc/libraries/containers/multimap.h
$(NEKO_SYSTEM_EXPORT_SRC)/system.c $(NEKO_SYSTEM_EXPORT_SRC)/manifest.json &: $(NEKO_NV)/system_export_patch.py $(NEKO_NV)/sys_export_cache_boot.h src/kernel/core/system.c $(NEKO_SYSTEM_EXPORT_EVIDENCE)
	python3 -I $(NEKO_NV)/system_export_patch.py --source $(CURDIR) --out $(NEKO_SYSTEM_EXPORT_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SYSTEM_EXPORT_SRC)/system.c,$(OUTPUTDIR)/system-export-native.o))
$(OUTPUTDIR)/system-export-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/src/kernel/core
$(OUTPUTDIR)/system-export-native.o: $(NEKO_SYSTEM_EXPORT_SRC)/manifest.json $(NEKO_NV)/sys_export_cache_boot.h $(NEKO_NV)/platform_os.h $(NEKO_NV)/port.h $(NEKO_NV)/caps_os.h $(NEKO_NV)/rmapi_lock_boot.h $(NEKO_NV)/rmapi_cache_os.h $(NEKO_NV)/server_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/gpu_lock_boot.h $(NEKO_NV)/rm_locks_boot.h $(NEKO_NV)/oplog_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/sys_export_cache_boot.c))
$(OUTPUTDIR)/sys_export_cache_boot.o: $(NEKO_NV)/sys_export_cache_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h $(NEKO_NV)/port.h $(NEKO_NV)/log.h $(NEKO_NV)/bridge.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/sys_export_cache_boot.h
# Exact actual generated NVOC child constructors/classes and original
# CarveoutMgr lifecycle. Private real Object parent only, no OBJSYS.
NEKO_SYS_CHILD_SRC := $(OUTPUTDIR)/sys-child-src
$(NEKO_SYS_CHILD_SRC)/g_platform_nvoc.c $(NEKO_SYS_CHILD_SRC)/g_carveout_mgr_nvoc.c $(NEKO_SYS_CHILD_SRC)/carveout_mgr.c $(NEKO_SYS_CHILD_SRC)/manifest.json &: $(NEKO_NV)/sys_child_boot_patch.py $(NEKO_NV)/sys_child_boot.h generated/g_platform_nvoc.c generated/g_carveout_mgr_nvoc.c src/kernel/gpu/mem_mgr/carveout_mgr.c src/kernel/core/system.c generated/g_platform_nvoc.h generated/g_carveout_mgr_nvoc.h generated/g_object_nvoc.c generated/g_object_nvoc.h inc/kernel/platform/nbsi/nbsi_table.h inc/kernel/platform/nbsi/nbsi_read.h src/kernel/platform/platform.c src/kernel/platform/nbsi/nbsi_init.c src/libraries/nvoc/src/runtime.c
	python3 -I $(NEKO_NV)/sys_child_boot_patch.py --source $(CURDIR) --out $(NEKO_SYS_CHILD_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SYS_CHILD_SRC)/g_platform_nvoc.c,$(OUTPUTDIR)/g-platform-native.o))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SYS_CHILD_SRC)/g_carveout_mgr_nvoc.c,$(OUTPUTDIR)/g-carveout-native.o))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_SYS_CHILD_SRC)/carveout_mgr.c,$(OUTPUTDIR)/carveout-native.o))
$(OUTPUTDIR)/g-platform-native.o $(OUTPUTDIR)/g-carveout-native.o $(OUTPUTDIR)/carveout-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/generated -I$(CURDIR)/src/kernel/gpu/mem_mgr
$(OUTPUTDIR)/g-platform-native.o $(OUTPUTDIR)/g-carveout-native.o $(OUTPUTDIR)/carveout-native.o: $(NEKO_SYS_CHILD_SRC)/manifest.json $(NEKO_NV)/sys_child_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/sys_child_boot.c))
$(OUTPUTDIR)/sys_child_boot.o: $(NEKO_NV)/sys_child_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h $(NEKO_NV)/port.h $(NEKO_NV)/log.h $(NEKO_NV)/bridge.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/sys_child_boot.h
# One actual generated OBJGPUMGR allocation seam. Original gpu_mgr.c and
# all genuine GpuArch/HAL class descriptors remain unchanged, including
# the constructor allocation assertions and destructor RTTI dependencies.
NEKO_GPUMGR_CHILD_SRC := $(OUTPUTDIR)/gpumgr-child-src
$(NEKO_GPUMGR_CHILD_SRC)/g_gpu_mgr_nvoc.c $(NEKO_GPUMGR_CHILD_SRC)/manifest.json &: $(NEKO_NV)/gpumgr_child_patch.py $(NEKO_NV)/gpumgr_child_boot.h generated/g_gpu_mgr_nvoc.c generated/g_gpu_mgr_nvoc.h src/kernel/gpu_mgr/gpu_mgr.c src/kernel/core/system.c generated/g_object_nvoc.c generated/g_object_nvoc.h src/libraries/nvoc/src/runtime.c src/libraries/containers/list.c generated/g_gpu_arch_nvoc.c generated/g_gpu_arch_nvoc.h src/kernel/gpu/gpu_arch.c generated/g_gpu_halspec_nvoc.c generated/g_gpu_halspec_nvoc.h generated/g_chips2halspec_nvoc.c ../common/sdk/nvidia/inc/ctrl/ctrlc56f.h src/kernel/gpu/arch/hopper/kern_gpu_arch_gh100.c src/kernel/gpu/arch/turing/kern_gpu_arch_tu102.c src/kernel/gpu/arch/t23x/kern_gpu_arch_t234d.c src/kernel/gpu/arch/blackwell/kern_gpu_arch_gb10b.c
	python3 -I $(NEKO_NV)/gpumgr_child_patch.py --source $(CURDIR) --out $(NEKO_GPUMGR_CHILD_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_GPUMGR_CHILD_SRC)/g_gpu_mgr_nvoc.c,$(OUTPUTDIR)/g-gpumgr-native.o))
$(OUTPUTDIR)/g-gpumgr-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/generated
$(OUTPUTDIR)/g-gpumgr-native.o: $(NEKO_GPUMGR_CHILD_SRC)/manifest.json $(NEKO_NV)/gpumgr_child_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/gpumgr_child_boot.c))
$(OUTPUTDIR)/gpumgr_child_boot.o: $(NEKO_NV)/gpumgr_child_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h $(NEKO_NV)/port.h $(NEKO_NV)/log.h $(NEKO_NV)/bridge.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/gpumgr_child_boot.h
# Genuine private Fabric NVOC child workflow: original class/policy and
# destructor assertions, correct original invalid node sentinel before
# allocation. No fabric operations are retained in the signed probe.
NEKO_FABRIC_CHILD_SRC := $(OUTPUTDIR)/fabric-child-src
$(NEKO_FABRIC_CHILD_SRC)/g_fabric_nvoc.c $(NEKO_FABRIC_CHILD_SRC)/fabric.c $(NEKO_FABRIC_CHILD_SRC)/manifest.json &: $(NEKO_NV)/fabric_child_patch.py $(NEKO_NV)/fabric_child_boot.h generated/g_fabric_nvoc.c src/kernel/compute/fabric.c generated/g_fabric_nvoc.h generated/g_object_nvoc.c generated/g_object_nvoc.h src/libraries/nvoc/src/runtime.c src/kernel/core/system.c src/libraries/containers/list.c src/libraries/containers/multimap.c src/libraries/containers/map.c
	python3 -I $(NEKO_NV)/fabric_child_patch.py --source $(CURDIR) --out $(NEKO_FABRIC_CHILD_SRC)
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_FABRIC_CHILD_SRC)/g_fabric_nvoc.c,$(OUTPUTDIR)/g-fabric-native.o))
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_FABRIC_CHILD_SRC)/fabric.c,$(OUTPUTDIR)/fabric-native.o))
$(OUTPUTDIR)/g-fabric-native.o $(OUTPUTDIR)/fabric-native.o: CFLAGS += -I$(NEKO_NV) -I$(CURDIR)/generated -I$(CURDIR)/src/kernel/compute
$(OUTPUTDIR)/g-fabric-native.o $(OUTPUTDIR)/fabric-native.o: $(NEKO_FABRIC_CHILD_SRC)/manifest.json $(NEKO_NV)/fabric_child_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/fabric_child_boot.c))
$(OUTPUTDIR)/fabric_child_boot.o: $(NEKO_NV)/fabric_child_boot.h $(NEKO_NV)/registry_boot.h $(NEKO_NV)/native_init_patch.h $(NEKO_NV)/rm_start.h $(NEKO_NV)/port.h $(NEKO_NV)/log.h $(NEKO_NV)/bridge.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/fabric_child_boot.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/pci.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/mmio.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/adapter_state.c))
$(OUTPUTDIR)/adapter_state.o $(OUTPUTDIR)/port.o $(OUTPUTDIR)/pages.o $(OUTPUTDIR)/screen_os.o $(OUTPUTDIR)/device_facts_os.o: $(NEKO_NV)/adapter_state.h $(NEKO_NV)/adapter_lifetime.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/nvlink_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/process_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/screen_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/platform_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/cc_platform.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/caps_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/sys_platform.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rng_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/memory_stats_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/acpi_namespace_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/desktop_services_os.c))
$(OUTPUTDIR)/desktop_services_os.o: $(NEKO_NV)/desktop_services_os.h
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/optional_platform_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/trace_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/cache_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/device_facts_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/temp_file_os.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rm_file_private.c))
$(OUTPUTDIR)/rm_file_private.o: $(NEKO_NV)/rm_file_private.h $(NEKO_NV)/port.h $(NEKO_NV)/rm_start.h
$(OUTPUTDIR)/port.o: $(NEKO_NV)/rm_file_private.h $(NEKO_NV)/file_state.h
# Production has no RM user-page import/registration. The signed
# synchronous diagnostic exercises the exact source under private names;
# audit_native.mk separately builds its genuine vendor ABI raw only.
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_NV)/user_pages_os.c,$(OUTPUTDIR)/user-pages-diag.o))
$(OUTPUTDIR)/user-pages-diag.o: CFLAGS += -Dos_lock_user_pages=neko_nv_fixture_lock_user_pages -Dos_unlock_user_pages=neko_nv_fixture_unlock_user_pages
$(OUTPUTDIR)/user-pages-diag.o: $(NEKO_NV)/user_pages_os.h
# The ordinary-x86 TDISP profile is not admitted as a vendor ABI in the
# released probe. Build exactly the same source with all private names;
# audit_native.mk compiles the actual ABI only for the raw closure.
$(eval $(call DEFINE_OBJECT_RULE_WITH_OBJECT_NAME,TARGET,$(NEKO_NV)/tdisp_platform.c,$(OUTPUTDIR)/tdisp-platform-diag.o))
$(OUTPUTDIR)/tdisp-platform-diag.o: CFLAGS += -DNEKO_NV_TDISP_DIAGNOSTIC=1
$(OUTPUTDIR)/tdisp-platform-diag.o: $(NEKO_NV)/tdisp_platform.h $(NEKO_NV)/cc_platform.h $(NEKO_NV)/platform_os.h $(NEKO_NV)/bridge.h
include $(NEKO_NV)/mbedtls.mk
# coreInitializeRm -> sysConstruct -> threadStateGlobalAlloc. Retain only this
# real prerequisite, not unresolved GPU/OBJSYS or full RM startup entry points.
RM_THREAD_OBJS := $(addprefix $(OUTPUTDIR)/,rm_start.o gpu-lock-native.o rm-locks-native.o gpu_lock_boot.o thread-state-native.o tls-native.o map.o os_init.o system-export-native.o sys_export_cache_boot.o g-platform-native.o g-carveout-native.o carveout-native.o sys_child_boot.o platform.o nbsi_init.o g-gpumgr-native.o gpumgr_child_boot.o g_gpu_arch_nvoc.o g_gpu_halspec_nvoc.o g_chips2halspec_nvoc.o gpu_arch.o kern_gpu_arch_gh100.o kern_gpu_arch_tu102.o kern_gpu_arch_t234d.o kern_gpu_arch_gb10b.o g-fabric-native.o fabric-native.o fabric_child_boot.o log_boot.o nvlog-printf-native.o nvlog-native.o os-stubs-native.o mcfg_os.o registry_boot.o registry-native.o rmapi-lock-native.o rmapi_lock_boot.o rmapi-cache-native.o rmapi_cache_os.o rs-server-native.o sharing-native.o server_boot.o oplog-native.o oplog_boot.o list.o multimap.o os.o gpu_mgr.o nvlink_os.o nvlink_lib_mgmt.o nvlink_lock.o adapter_state.o process_os.o rm_start_hal.o runtime.o g_object_nvoc.o g_hal_mgr_nvoc.o g_hal_nvoc.o screen_os.o platform_os.o cc_platform.o caps_os.o sys_platform.o rng_os.o memory_stats_os.o acpi_namespace_os.o desktop_services_os.o optional_platform_os.o trace_os.o cache_os.o device_facts_os.o temp_file_os.o rm_file_private.o user-pages-diag.o tdisp-platform-diag.o)
# Exact original NVPort core unit with read-only private-ref observer only.
PORT_OBJS := $(filter-out $(OUTPUTDIR)/core.o,$(call BUILD_OBJECT_LIST,$(filter src/libraries/nvport/%.c,$(SRCS)))) $(OUTPUTDIR)/port-core-native.o
$(OUTPUTDIR)/neko-runtime.o: $(NV_PROBE_INPUTS) $(OUTPUTDIR)/port.o $(OUTPUTDIR)/pages.o $(OUTPUTDIR)/gsp.o $(OUTPUTDIR)/kernel-gsp-native.o $(OUTPUTDIR)/nvassert-early.o $(OUTPUTDIR)/nvstatus.o $(OUTPUTDIR)/osapi-native.o $(OUTPUTDIR)/pci.o $(OUTPUTDIR)/mmio.o $(RM_THREAD_OBJS) $(PORT_OBJS) $(NEKO_SPDM_OBJS) $(NEKO_NV)/rm.mk
	$(LD) -r --gc-sections $(NV_PROBE_ROOTS) -u neko_nv_port_start -u neko_nv_port_stop -u neko_nv_port_check \
		-u neko_nv_port_base_start -u neko_nv_port_base_stop -u neko_nv_port_base_check -u neko_nv_port_base_idle -u neko_nv_port_base_ref_check \
		-u neko_nv_control_events_start -u neko_nv_control_events_stop -u neko_nv_control_events_check -u neko_nv_control_events_absent \
		-u neko_nv_gsp_image_size -u nv_get_ctl_state -u neko_nv_pages_check -u nv_alloc_pages -u nv_free_pages \
		-u neko_nv_dma32_check \
		-u nv_dma_map_alloc -u nv_dma_unmap_alloc -u nv_alloc_kernel_mapping -u nv_free_kernel_mapping \
		-u nv_inc_alloc_refcount -u nv_dec_alloc_refcount -u nv_get_num_phys_pages -u nv_get_phys_pages \
		-u os_get_page -u os_put_page -u os_count_tail_pages -u os_get_page_refcount -u neko_nv_phys_refs_check \
		-u os_get_reclaimable_memory_usage -u nv_get_device_memory_config -u nv_dma_is_map_resource_usable -u neko_nv_memory_stats_check \
		-u neko_nv_thread_state_start -u neko_nv_thread_state_stop -u neko_nv_thread_state_check \
		-u neko_nv_thread_init_failure_check -u neko_nv_thread_init_failure_status \
		-u neko_nv_gpu_lock_boot_check -u neko_nv_rm_locks_boot_check -u neko_nv_gpu_lock_boot_clean -u neko_nv_gpu_lock_native_idle -u neko_nv_gpu_lock_native_empty_ready -u rmGpuLockInfoInit -u rmGpuLockInfoDestroy -u neko_nv_early_assertions_clear \
		-u neko_nv_log_init_failure_check -u neko_nv_log_init_failure_status \
		-u neko_nv_hal_start -u neko_nv_hal_stop -u neko_nv_hal_match_ga106 -u neko_nv_hal_check \
		-u neko_nv_log_start -u neko_nv_log_stop -u neko_nv_log_check -u neko_nv_log_apply_registry \
		-u neko_nv_log_sink_start -u neko_nv_log_sink_stop -u neko_nv_log_sink_check -u neko_nv_log_vendor_start -u neko_nv_log_vendor_stop \
		-u neko_nv_log_vendor_absent -u neko_nv_log_vendor_ref_check -u neko_nv_log_vendor_state_check -u neko_nv_log_resources_live \
		-u neko_nv_registry_start -u neko_nv_registry_check -u neko_nv_registry_stop \
		-u neko_nv_registry_boot_check -u neko_nv_registry_boot_clean -u neko_nv_registry_native_idle -u neko_nv_registry_native_generation \
		-u neko_nv_rmapi_lock_boot_check -u neko_nv_rmapi_lock_boot_clean \
		-u neko_nv_rmapi_cache_fixture -u neko_nv_rmapi_cache_fixture_status -u neko_nv_rmapi_cache_boot_clean \
		-u neko_nv_server_boot_check -u neko_nv_server_boot_clean \
		-u neko_nv_oplog_boot_check -u neko_nv_oplog_boot_clean \
		-u neko_nv_sys_export_cache_boot_check -u neko_nv_sys_export_cache_boot_clean \
		-u neko_nv_sys_child_boot_check -u neko_nv_sys_child_boot_clean \
		-u neko_nv_gpumgr_child_boot_check -u neko_nv_gpumgr_child_boot_clean \
		-u neko_nv_fabric_child_boot_check -u neko_nv_fabric_child_boot_clean \
		-u neko_nv_pci_check_abi -u os_pci_remove_supported -u os_pci_remove -u os_pci_trigger_flr -u os_enable_pci_req_atomics \
		-u os_delay -u os_delay_us -u os_schedule -u os_get_system_time \
		-u os_alloc_wait_queue -u os_free_wait_queue -u os_wait_interruptible -u os_wait_uninterruptible -u os_wake_up \
		-u os_alloc_rwlock -u os_free_rwlock -u os_acquire_rwlock_read -u os_acquire_rwlock_write \
		-u os_cond_acquire_rwlock_read -u os_cond_acquire_rwlock_write -u os_release_rwlock_read -u os_release_rwlock_write \
		-u os_get_cpu_count -u os_get_cpu_number -u os_get_cpu_frequency -u os_is_efi_enabled \
		-u os_memcpy_from_user -u os_memcpy_to_user -u neko_nv_user_copy_check \
		-u neko_nv_process_snapshot -u neko_nv_process_kernel_check -u neko_nv_pid_token_get -u neko_nv_pid_token_value -u neko_nv_pid_token_put \
		-u os_get_euid -u os_get_current_process_flags -u os_get_pid_info -u os_put_pid_info -u os_find_ns_pid -u os_is_init_ns \
		-u os_is_administrator -u os_check_access \
		-u nv_get_screen_info -u neko_nv_screen_check -u neko_nv_screen_check_adapter \
		-u neko_nv_platform_check -u neko_nv_platform_uptime -u os_flush_cpu_write_combine_buffer -u nv_log_error -u os_dump_stack -u os_bug_check -u os_get_version_info \
		-u nv_emit_tracepoint_gpu_op_event -u neko_nv_trace_snapshot -u neko_nv_trace_check \
		-u os_flush_cpu_cache_all -u os_flush_user_cache -u neko_nv_cache_check \
		-u nv_pci_read_gpu_pdi_from_dvsec -u nv_get_current_irq_type -u nv_get_current_irq_priv_data -u neko_nv_device_facts_check -u neko_nv_device_facts_check_adapter \
		-u os_allocate_temporary_file -u os_close_file -u os_read_file -u os_write_file -u os_get_max_user_va -u neko_nv_temp_abi_check \
		-u neko_nv_empty_file_create -u neko_nv_empty_file_destroy -u neko_nv_empty_file_generation -u neko_nv_empty_file_poll -u neko_nv_empty_file_check -u neko_nv_empty_file_lock_check -u neko_nv_empty_file_counts \
		-u neko_nv_empty_control_file_create -u neko_nv_empty_file_all_cold \
		-u neko_nv_user_pages_fixture \
		-u os_get_monotonic_time_ns -u os_get_monotonic_time_ns_hr -u os_page_shift -u os_page_size -u os_dbg_init \
		-u neko_nv_cc_platform_start -u neko_nv_cc_platform_ready -u neko_nv_cc_platform_check \
		-u neko_nv_tdisp_fixture_start -u neko_nv_tdisp_fixture_ready -u neko_nv_tdisp_fixture_check -u neko_nv_fixture_tdisp_enabled -u neko_nv_fixture_tdisp_tdi_run_state -u neko_nv_fixture_map_protected \
		-u os_cc_enabled -u os_cc_sev_snp_enabled -u os_cc_sme_enabled -u os_cc_snp_vtom_enabled -u os_cc_tdx_enabled \
		-u neko_nv_caps_start -u neko_nv_caps_stop -u neko_nv_caps_check -u nvidia_caps_root \
		-u neko_nv_caps_root_start -u neko_nv_caps_root_check -u neko_nv_caps_root_stop -u neko_nv_caps_full_system_check \
		-u neko_nv_caps_handoff_check -u neko_nv_caps_handoff_status \
		-u os_nv_cap_init -u os_nv_cap_create_dir_entry -u os_nv_cap_create_file_entry -u os_nv_cap_destroy_entry \
		-u neko_nv_sys_platform_check -u os_is_nvswitch_present -u nv_platform_supports_s0ix -u nv_is_chassis_notebook \
		-u nv_acpi_is_battery_present -u nv_acpi_ddc_method -u nv_acpi_dod_method -u nv_acpi_dsm_method -u nv_acpi_mux_method -u nv_acpi_rom_method \
		-u nv_acpi_methods_init -u nv_acpi_methods_uninit -u nv_acpi_get_powersource -u nv_acpi_d3cold_dsm_for_upstream_port \
		-u nv_dynamic_power_available -u nv_allow_runtime_suspend -u nv_disallow_runtime_suspend -u os_supports_kernel_suspend_notifiers \
		-u nv_i2c_add_adapter -u nv_i2c_del_adapter -u neko_nv_desktop_services_check \
		-u neko_nv_acpi_namespace_check -u neko_nv_acpi_static_config_ready -u neko_nv_acpi_static_config_check -u osInitSystemStaticConfig \
		-u osInitGetAcpiTable -u osGetAcpiTable -u neko_nv_mcfg_check \
		-u neko_nv_optional_platform_check -u os_cgroup_implementation -u os_cgroup_for_pid -u os_cgroup_get_from_fd -u os_cgroup_parent -u os_dmem_cgroup_state_evict_valuable \
		-u os_is_grid_supported -u os_get_grid_csp_support -u os_call_vgpu_vfio -u os_device_vm_present -u os_inject_vgx_msi \
		-u os_dma_buf_enabled -u os_imex_channel_is_supported -u os_imex_channel_count -u os_imex_channel_get \
		-u os_get_random_bytes -u libspdm_random_bytes -u neko_nv_rng_check \
		-u neko_nv_mmio_check_abi -u os_map_kernel_space -u os_unmap_kernel_space \
		-u neko_nv_adapter_create -u neko_nv_adapter_seal -u neko_nv_adapter_unpublished_retire_all -u neko_nv_adapter_boot_clean -u neko_nv_adapter_state_check -u neko_nv_adapter_conversion_check -u neko_nv_adapter_reservation_status \
		-u neko_nv_dma_report_ga106 -u neko_nv_dma_prepare_pending -u neko_nv_dma_prepared_request -u neko_nv_dma_detach_build -u neko_nv_dma_detach_close -u neko_nv_dma_pending_request -u nv_set_dma_address_size \
		-u neko_nv_nvlink_check -u nvlink_acquireLock -u nvlink_assert -u nvlink_free -u nvlink_malloc -u nvlink_memcpy \
		-u nvlink_memset -u nvlink_releaseLock -u nvlink_sleep -u nvlink_allocLock -u nvlink_freeLock -u nvlink_isLockOwner -u nvlink_print \
		-u neko_nv_gsp_stage -u neko_nv_gsp_stage_release -u neko_nv_gsp_stage_check -u neko_nv_gsp_stage_sizes \
		-u neko_nv_bindata_stage -u neko_nv_bindata_stage_release -u neko_nv_bindata_stage_size -u neko_nv_bindata_stage_data -u neko_nv_bindata_stage_check $(NEKO_SPDM_ROOTS) -u neko_nv_spdm_check -o $@ $(filter %.o,$^)
	llvm-objcopy --strip-unneeded $@
	@for sym in neko_nv_tdisp_fixture_start neko_nv_tdisp_fixture_ready neko_nv_tdisp_fixture_check neko_nv_fixture_tdisp_enabled neko_nv_fixture_tdisp_tdi_run_state neko_nv_fixture_map_protected; do \
		llvm-nm --defined-only $@ | grep -Eq " [TD] $${sym}"'$$' || { echo "missing private TDISP fixture symbol: $$sym"; exit 1; }; done
	@if llvm-nm --defined-only $@ | grep -Eq ' [TD] (os_tdisp_enabled|os_is_tdisp_tdi_run_state|os_map_device_paddr_range_protected|neko_nv_tdisp_platform_(start|ready|check))$$'; then \
		echo 'raw TDISP ABI unexpectedly retained in signed probe'; exit 1; fi
