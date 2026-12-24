# Invoke explicitly from the project root. No host target libraries, package manager or GPU.
SHELL := /bin/sh
SDK := build/nvidia-vkprobe-sdk
LIB := build/nvidia-userspace-input/root/lib64
OUT := build/nvidia-vkprobe-out
SRC := tests/drivers/nvidia/vkprobe.c
CROSS_CLANG ?= clang
.PHONY: vkprobe
vkprobe:
	python3 tests/drivers/nvidia/vkprobe-shaders.py
	@set -eu; for f in "$(SDK)/include/vulkan/vulkan.h" "$(SDK)/include/vulkan/vulkan_core.h" \
	    "$(SDK)/include/stddef.h" "$(SDK)/include/stdio.h" "$(SDK)/crt/crt1.o" "$(SDK)/crt/crti.o" \
	    "$(SDK)/crt/crtn.o" "$(LIB)/ld-linux-x86-64.so.2" "$(LIB)/libvulkan.so.1" "$(LIB)/libc.so.6"; do \
	    test -f "$$f" || { echo "vkprobe: missing trusted project SDK/runtime file: $$f" >&2; exit 1; }; done
	@set -eu; umask 077; mkdir -p "$(OUT)"; \
	    LC_ALL=C SOURCE_DATE_EPOCH=0 $(CROSS_CLANG) --target=x86_64-linux-gnu --sysroot="$(SDK)" -fuse-ld=lld \
	      -std=c11 -O2 -Wall -Wextra -Werror -fno-ident -fno-pie -no-pie -fno-stack-protector -nostdinc -nostdlib \
	      -isystem "$(SDK)/include" -isystem "$(SDK)/include/x86_64-linux-gnu" \
	      -Wl,--build-id=sha1 -Wl,--dynamic-linker,/lib64/ld-linux-x86-64.so.2 -Wl,-rpath-link,"$(LIB)" \
	      "$(SDK)/crt/crt1.o" "$(SDK)/crt/crti.o" "$(SRC)" "$(LIB)/libvulkan.so.1" "$(LIB)/libc.so.6" \
	      "$(SDK)/crt/crtn.o" -o "$(OUT)/vkprobe.tmp"; mv "$(OUT)/vkprobe.tmp" "$(OUT)/vkprobe"; \
	    sha256sum "$(OUT)/vkprobe"
