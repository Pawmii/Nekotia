# Diagnostic only: build every pinned upstream unit with native x86-64
# codegen (identical portability flags to rm.mk), in an isolated output dir.
# No Nekotia adapter sources, Linux .ko, release image or signing target.
CFLAGS += -I. -fno-asynchronous-unwind-tables -fno-unwind-tables
CFLAGS += -fcf-protection=none -mindirect-branch=thunk-inline

# This isolated output directory is the native-codegen revision. If the
# compilation flags change, use a new output directory revision; changes to
# manifest/report generation alone must not invalidate all vendor units.
.PHONY: audit-native-startup
audit-native-startup: $(OUTPUTDIR)/startup-native.audit.o $(OUTPUTDIR)/vendor-native.objects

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
