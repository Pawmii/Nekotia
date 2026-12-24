# Diagnostic only: build every pinned upstream unit with native x86-64
# codegen (identical portability flags to rm.mk), in an isolated output dir.
# No Linux .ko, release image or signing target. The raw-only native work
# adapter below is a separate input, never a vendor unit or shipping object.
CFLAGS += -I. -fno-asynchronous-unwind-tables -fno-unwind-tables
CFLAGS += -fcf-protection=none -mindirect-branch=thunk-inline

$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/rm_work_os.c))
$(OUTPUTDIR)/rm_work_os.o: $(NEKO_NV)/rm_work_os.h $(NEKO_NV)/port.h $(NEKO_NV)/cc_platform.h $(NEKO_NV)/sys_platform.h $(NEKO_NV)/acpi_namespace_os.h
# CPU-only vendor pin/unpin ABI is a genuine raw provider, not shipped as
# an RM registration/import path; signed diagnostics use private aliases.
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/user_pages_os.c))
$(OUTPUTDIR)/user_pages_os.o: $(NEKO_NV)/user_pages_os.h
# Actual native ordinary-platform TDISP ABI, never a signed release input.
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/tdisp_platform.c))
$(OUTPUTDIR)/tdisp_platform.o: $(NEKO_NV)/tdisp_platform.h $(NEKO_NV)/cc_platform.h $(NEKO_NV)/platform_os.h $(NEKO_NV)/bridge.h


# This isolated output directory is the native-codegen revision. If the
# compilation flags change, use a new output directory revision; changes to
# manifest/report generation alone must not invalidate all vendor units.
.PHONY: audit-native-startup
audit-native-startup: $(OUTPUTDIR)/startup-native.audit.o $(OUTPUTDIR)/vendor-native.objects $(OUTPUTDIR)/rm_work_os.o $(OUTPUTDIR)/user_pages_os.o $(OUTPUTDIR)/tdisp_platform.o

$(OUTPUTDIR)/startup-native.audit.o: $(OBJS)
	$(LD) -r --gc-sections -u rm_init_rm -u rm_shutdown_rm -o $@ $(OBJS)
	llvm-objcopy --strip-unneeded $@

define NEKO_AUDIT_NEWLINE


endef
NEKO_AUDIT_EMPTY :=
NEKO_AUDIT_SPACE := $(NEKO_AUDIT_EMPTY) $(NEKO_AUDIT_EMPTY)
$(OUTPUTDIR)/vendor-native.objects: $(OBJS) $(NEKO_NV)/audit_native.mk
	$(file >$@,$(subst $(NEKO_AUDIT_SPACE),$(NEKO_AUDIT_NEWLINE),$(strip $(OBJS))))
	@:
