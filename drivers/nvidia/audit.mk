# Include after NVIDIA's Makefile. Its usual final link merges the per-function
# sections, so start from the constituent objects to measure just RM startup.
.PHONY: audit-startup
audit-startup: $(OBJS)
	$(LD) -r --gc-sections -u rm_init_rm -u rm_shutdown_rm -o $(OUTPUTDIR)/startup.o $(OBJS)
	llvm-objcopy --strip-unneeded $(OUTPUTDIR)/startup.o
