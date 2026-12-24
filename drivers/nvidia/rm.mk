# Included after NVIDIA's src/nvidia/Makefile, with paths relative to that directory.
# Keep individual sections until link time so we can port one RM entry point at a time.
CFLAGS += -I. -fno-asynchronous-unwind-tables -fno-unwind-tables
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/bridge.c))

$(OUTPUTDIR)/probe.o: $(OUTPUTDIR)/bridge.o $(OUTPUTDIR)/gpu_mgr.o $(OUTPUTDIR)/os-hypervisor.o $(NEKO_NV)/rm.mk
	$(LD) -r --gc-sections -u nv_printf -u neko_nv_match -u neko_nv_chip -u neko_nv_version_check \
		-u nv_get_firmware -u nv_put_firmware -u neko_nv_verify_ga10x -u neko_nv_version -u neko_nv_boot_offset -o $@ $(filter %.o,$^)
	llvm-objcopy --strip-unneeded $@

# The Linux build refers to external retpoline symbols. Generate inline thunks
# for the freestanding driver so no Linux kernel helper is required.
CFLAGS += -fcf-protection=none -mindirect-branch=thunk-inline
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/port.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/pages.c))
$(eval $(call DEFINE_OBJECT_RULE,TARGET,$(NEKO_NV)/gsp.c))
PORT_OBJS := $(call BUILD_OBJECT_LIST,$(filter src/libraries/nvport/%.c,$(SRCS)))
$(OUTPUTDIR)/neko-runtime.o: $(OUTPUTDIR)/port.o $(OUTPUTDIR)/pages.o $(OUTPUTDIR)/gsp.o $(OUTPUTDIR)/nvassert.o $(OUTPUTDIR)/nvstatus.o $(OUTPUTDIR)/osapi.o $(PORT_OBJS) $(NEKO_NV)/rm.mk
	$(LD) -r --gc-sections -u neko_nv_port_start -u neko_nv_port_stop -u neko_nv_port_check \
		-u neko_nv_gsp_image_size -u nv_get_ctl_state -u neko_nv_pages_check -u nv_alloc_pages -u nv_free_pages \
		-u nv_dma_map_alloc -u nv_dma_unmap_alloc -u nv_alloc_kernel_mapping -u nv_free_kernel_mapping -o $@ $(filter %.o,$^)
	llvm-objcopy --strip-unneeded $@
