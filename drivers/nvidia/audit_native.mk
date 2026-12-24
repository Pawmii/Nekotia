# Diagnostic only: build every pinned upstream unit with native x86-64
# codegen (identical portability flags to rm.mk), in an isolated output dir.
# No Nekotia adapter sources, Linux .ko, release image or signing target.
CFLAGS += -I. -fno-asynchronous-unwind-tables -fno-unwind-tables
CFLAGS += -fcf-protection=none -mindirect-branch=thunk-inline

# Rebuild native units if the native audit compilation flags change.
$(OBJS): $(NEKO_NV)/audit_native.mk

.PHONY: audit-native-startup
audit-native-startup: $(OUTPUTDIR)/startup-native.audit.o $(OUTPUTDIR)/vendor-native.objects

$(OUTPUTDIR)/startup-native.audit.o: $(OBJS) $(NEKO_NV)/audit_native.mk
	$(LD) -r --gc-sections -u rm_init_rm -u rm_shutdown_rm -o $@ $(OBJS)
	llvm-objcopy --strip-unneeded $@

$(OUTPUTDIR)/vendor-native.objects: $(OBJS) $(NEKO_NV)/audit_native.mk
	@printf '%s\n' $(OBJS) > $@
