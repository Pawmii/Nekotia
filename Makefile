# Nekotia build: C# kernel → (nekoc) → C++ → (clang) → ELF → (Limine + xorriso) → ISO → QEMU
#
#   make            kernel ELF (build/nekotia.elf)
#   make run-host   run the kernel as a Linux process (no QEMU needed)
#   make iso        bootable hybrid BIOS/UEFI ISO (needs limine + xorriso)
#   make run        boot the ISO in QEMU (BIOS), serial on this terminal
#   make run-desktop  the same, straight into the desktop (DESKTOP=NAME chooses one, see below)
#   make run-uefi   same with OVMF firmware
#                   FULLSCREEN=1 with any of the three: over the whole screen
#   make debug      QEMU paused with a gdb stub on :1234
#   make test       boot in QEMU (BIOS + UEFI), run the self tests, fail on any failure
#   make user       user programs (user/NAME → build/user/bin/NAME → /bin/NAME in the initrd)
#   make initrd     build/initrd.tar: /bin (the programs) + everything under initrd/
#   make check      nekoc diagnostics only
#   make test-nekoc nekoc's own tests (tests/nekoc)
#   make nvidia     build the experimental NVIDIA probe and bootable ISO separately
#   make test-nvidia   run RM host checks and QEMU self tests
#   make doctor     check that the toolchain is installed

NV_BUILD   := build/nvidia$(if $(NVIDIA_FW_DIR),-fw)
BUILD      ?= $(if $(filter 1,$(NVIDIA)),$(NV_BUILD),build)
# nekoc output and the nekoc binary are shared by all build flavours (see nekotia.json "output")
GEN        := build/gen
NEKOC_DIR  := build/tools/nekoc
DEBUG_BUILD := build/debug
NEKOC_DLL  := $(NEKOC_DIR)/nekoc.dll
NEKOC      := dotnet $(NEKOC_DLL)

CXX        ?= clang++
CXX        := $(if $(filter default,$(origin CXX)),clang++,$(CXX))
LD         := $(shell command -v ld.lld 2>/dev/null || echo ld)
QEMU       ?= qemu-system-x86_64
XORRISO    ?= xorriso
LIMINE     ?= limine
LIMINE_DIR ?= $(firstword $(wildcard /usr/share/limine third_party/limine-bin))
OVMF       ?= $(firstword $(wildcard /usr/share/edk2/x64/OVMF.4m.fd /usr/share/edk2-ovmf/x64/OVMF.fd /usr/share/ovmf/x64/OVMF.fd /usr/share/OVMF/OVMF_CODE.fd))
# KVM when the host has it (tens of times faster, the desktop needs it to feel smooth), else TCG emulation.
ACCEL      ?= $(if $(wildcard /dev/kvm),-accel kvm -accel tcg,)
# VGA=virtio: the virtio-gpu driver (present + flip) instead of the standard VGA (bochs driver).
VGA        ?=
# Sound: an HDA controller with an output codec (drivers/hda.cpp, /dev/audio) and the PC speaker, both to the
# host's sound: pa (PulseAudio or PipeWire's pulse server) when one answers, else none (CI, headless machines:
# QEMU refuses to start with a pa backend it cannot connect to); AUDIO=pipewire / alsa / none to choose.
ifeq ($(origin AUDIO),undefined)
AUDIO      := $(if $(shell pactl info >/dev/null 2>&1 && echo yes),pa,none)
endif
AUDIO_FLAGS = -audiodev $(AUDIO),id=snd0 -machine pcspk-audiodev=snd0 -device ich9-intel-hda -device hda-output,audiodev=snd0
QEMU_BASE  ?= -M q35 $(ACCEL) $(if $(VGA),-vga $(VGA)) -cpu qemu64,+smep,+smap -m 512M -smp 4 -serial stdio -no-reboot -no-shutdown -rtc base=localtime
QEMU_FLAGS ?= $(QEMU_BASE) $(AUDIO_FLAGS)
# The macOS window: the picture grows with it (QEMU leaves that off), smoothly; Cmd+F or FULLSCREEN=1 fills the screen.
# Other systems keep QEMU's default display; DISPLAY_FLAGS="-display gtk,zoom-to-fit=on" and the like choose one.
FULLSCREEN ?=
ifeq ($(shell uname -s),Darwin)
DISPLAY_FLAGS ?= -display cocoa,zoom-to-fit=on,zoom-interpolation=on
endif
RUN_FLAGS   = $(QEMU_FLAGS) $(DISPLAY_FLAGS) $(if $(FULLSCREEN),-full-screen)
# make debug builds an -O0 kernel in build/debug for faithful C# line stepping in gdb
HEAP_SIZE  ?= 4194304  # initial kernel heap; it grows on demand

# ---------------------------------------------------------------- sources

CS_SOURCES  := $(shell find sdk kernel drivers/platform -type f \( -name '*.cs' -o -name '*.neko' \) -not -path '*/bin/*' -not -path '*/obj/*')
NEKOC_SRCS  := $(shell find tools/nekoc -type f \( -name '*.cs' -o -name '*.csproj' \) -not -path '*/bin/*' -not -path '*/obj/*')
RT_HEADERS  := $(wildcard runtime/include/neko/*.hpp)
CORE_SRCS   := $(wildcard runtime/src/core/*.cpp) $(wildcard runtime/src/fs/*.cpp) $(wildcard runtime/src/common/*.cpp)
KERNEL_SRCS := $(CORE_SRCS) $(wildcard runtime/src/freestanding/*.cpp) $(wildcard runtime/src/arch/x86_64/*.cpp)
KERNEL_ASM  := $(wildcard runtime/src/arch/x86_64/*.S) $(wildcard runtime/src/core/*.S) $(wildcard runtime/src/common/*.S)
HOST_SRCS   := $(CORE_SRCS) $(wildcard runtime/src/host/*.cpp)
CORE_ASM    := $(wildcard runtime/src/core/*.S) $(wildcard runtime/src/common/*.S)
FONT        := runtime/assets/fonts/ter-v16n.psf
GEN_CPP     := $(GEN)/nekotia.gen.cpp

# ---------------------------------------------------------------- flags

OPT        ?= -O2

COMMON_FLAGS := -std=c++20 $(OPT) -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable \
                -Wno-unused-but-set-variable -Wno-parentheses-equality -Wno-deprecated-volatile -fwrapv -fno-finite-loops \
                -Iruntime/include -I$(GEN) -MMD -MP

KERNEL_FLAGS := $(COMMON_FLAGS) --target=x86_64-unknown-none-elf -ffreestanding -fno-exceptions -fno-rtti \
                -fno-stack-protector -fno-stack-check -fno-pic -fno-pie -fno-threadsafe-statics \
                -fno-asynchronous-unwind-tables -fno-unwind-tables -mno-red-zone -mcmodel=kernel \
                -mno-mmx -mno-avx -fno-math-errno \
                -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer -fno-optimize-sibling-calls \
                -fno-delete-null-pointer-checks \
                -Iruntime/third_party/limine -DNEKO_HOSTED=0 -DNEKO_HEAP_SIZE=$(HEAP_SIZE)
KERNEL_LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 --gc-sections -T runtime/src/arch/x86_64/linker.ld

HOST_SAN   ?= -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_FLAGS := $(COMMON_FLAGS) -O1 -DNEKO_HOSTED=1 $(HOST_SAN)

KERNEL_OBJS := $(patsubst %,$(BUILD)/kernel/%.o,$(KERNEL_SRCS) $(KERNEL_ASM)) $(BUILD)/kernel/gen.o
HOST_OBJS   := $(patsubst %,$(BUILD)/host/%.o,$(HOST_SRCS) $(CORE_ASM)) $(BUILD)/host/gen.o

.PHONY: ports ports-all
.PHONY: all kernel gen check test-nekoc test-lsp test-debug host run-host iso run run-uefi run-desktop debug test doctor tools clean vscode-ext user initrd

all: kernel drivers

include drivers/build.mk

# ---------------------------------------------------------------- nekoc (C# → C++)

tools: $(NEKOC_DLL)

$(NEKOC_DLL): $(NEKOC_SRCS)
	dotnet build tools/nekoc/nekoc.csproj -c Release -o $(NEKOC_DIR) --nologo -v quiet -clp:ErrorsOnly
	@touch $@

gen: $(GEN_CPP)

$(GEN_CPP): $(NEKOC_DLL) $(CS_SOURCES) nekotia.json
	$(NEKOC) build

# nekoc's own tests: expected diagnostics, and valid code whose C++ must compile (tests/nekoc/).
test-nekoc: $(NEKOC_DLL)
	@python3 -I tests/nekoc/run.py

# The language server: an editor session over stdio (python), then the VS Code client against it
# (node, or VS Code's own node when only VS Code is installed).
test-lsp: $(NEKOC_DLL)
	@python3 -I tests/lsp/run.py
	@scripts/run-js.sh tests/lsp/client-test.js
	@scripts/run-js.sh tests/editor/activate-test.js

# The VS Code debugger end to end: make debug → headless QEMU → gdb, driven over DAP (needs gdb).
test-debug: $(DISK)
	@scripts/run-js.sh tests/debug/adapter-test.js

check: $(NEKOC_DLL)
	$(NEKOC) check
	@for p in $(USER_PROGRAMS); do $(NEKOC) check --config user/$$p/nekotia.json || exit 1; done

# ---------------------------------------------------------------- kernel ELF

kernel: $(BUILD)/nekotia.elf

# Two link passes: the second one adds the symbol/line table used by the stop screen.
$(BUILD)/nekotia.elf: $(MOD)/platform.ld $(KERNEL_OBJS) runtime/src/arch/x86_64/linker.ld scripts/gen-symbols.py
	$(LD) $(KERNEL_LDFLAGS) $(KERNEL_OBJS) -o $(BUILD)/nekotia.stage1.elf
	python3 -I scripts/gen-symbols.py $(BUILD)/nekotia.stage1.elf $(BUILD)/kernel/symbols.S
	$(CXX) --target=x86_64-unknown-none-elf -c $(BUILD)/kernel/symbols.S -o $(BUILD)/kernel/symbols.o
	$(LD) $(KERNEL_LDFLAGS) $(KERNEL_OBJS) $(BUILD)/kernel/symbols.o -o $@
	python3 -I scripts/gen-symbols.py --verify $(BUILD)/nekotia.stage1.elf $@
	@echo "kernel: $@ ($$(du -h $@ | cut -f1))"

$(BUILD)/kernel/%.cpp.o: %.cpp $(GEN_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(BUILD)/kernel/%.S.o: %.S $(FONT)
	@mkdir -p $(dir $@)
	$(CXX) --target=x86_64-unknown-none-elf -c $< -o $@

$(BUILD)/kernel/gen.o: $(GEN_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

# ---------------------------------------------------------------- user programs
#
# Every directory user/NAME with a nekotia.json ("target": "user") is a program: nekoc turns its C# into
# build/user/NAME/gen/*.cpp, which is linked with the user runtime (runtime/user/) into a static ELF at
# 0x400000. They go into /bin of the initrd (below), and the files under user/NAME/root/ into its root. So a program
# with its own repository only has to be cloned into user/NAME.

USER_PROGRAMS := $(sort $(patsubst user/%/nekotia.json,%,$(wildcard user/*/nekotia.json)))
ifneq ($(NV_COMPOSE_IPC_SMOKE),1)
USER_PROGRAMS := $(filter-out vkcompfixture,$(USER_PROGRAMS))
endif
USER_SDK      := $(shell find sdk/Nekotia.User sdk/Nekotia.Gui -name '*.cs') $(wildcard sdk/Nekotia.Sdk/*.cs)
USER_RT_SRCS  := runtime/user/src/user.cpp runtime/src/core/math.cpp runtime/src/freestanding/libc.cpp runtime/user/src/crt0.S \
                 runtime/src/common/exceptions.cpp runtime/src/common/jump.S
USER_FLAGS := -std=c++20 $(OPT) -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable \
              -Wno-unused-but-set-variable -Wno-parentheses-equality -Wno-deprecated-volatile -fwrapv -fno-finite-loops -MMD -MP \
              -Iruntime/user/include -Iruntime/include --target=x86_64-unknown-none-elf -ffreestanding \
              -fno-exceptions -fno-rtti -fno-stack-protector -fno-stack-check -fno-pic -fno-pie \
              -fno-threadsafe-statics -fno-asynchronous-unwind-tables -fno-unwind-tables -mno-mmx -mno-avx \
              -fno-math-errno -fno-omit-frame-pointer -fno-delete-null-pointer-checks -DNEKO_HOSTED=0
USER_LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 --gc-sections -T runtime/user/linker.ld
USER_RT_OBJS := $(patsubst %,$(BUILD)/user/rt/%.o,$(USER_RT_SRCS))
USER_BINS    := $(patsubst %,$(BUILD)/user/bin/%,$(USER_PROGRAMS))

user: $(USER_BINS)

$(BUILD)/user/rt/%.cpp.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(USER_FLAGS) -c $< -o $@

$(BUILD)/user/rt/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CXX) --target=x86_64-unknown-none-elf -c $< -o $@

# $(call user-program,NAME)
define user-program
build/user/$(1)/gen/nekotia.gen.cpp: $(NEKOC_DLL) $(wildcard user/$(1)/*.cs user/$(1)/*.neko) user/$(1)/nekotia.json $(USER_SDK)
	$(NEKOC) build --config user/$(1)/nekotia.json
	@touch $$@

$(BUILD)/user/$(1)/gen.o: build/user/$(1)/gen/nekotia.gen.cpp
	@mkdir -p $$(dir $$@)
	$(CXX) $(USER_FLAGS) -c $$< -o $$@

$(BUILD)/user/bin/$(1): $(BUILD)/user/$(1)/gen.o $(USER_RT_OBJS) runtime/user/linker.ld
	@mkdir -p $$(dir $$@)
	$(LD) $(USER_LDFLAGS) $(USER_RT_OBJS) $(BUILD)/user/$(1)/gen.o -o $$@
endef
$(foreach p,$(USER_PROGRAMS),$(eval $(call user-program,$(p))))
ifeq ($(NV_COMPOSE_IPC_SMOKE),1)
build/user/vkcompfixture/gen/nekotia.gen.cpp: user/nekowm/GpuOffscreen.cs
endif

# ---------------------------------------------------------------- Linux programs
#
# Static Linux binaries run through the kernel's Linux layer (runtime/src/core/linux.cpp). They need the musl
# toolchain from `make ports` (ports/musl.sh → build/sysroot); without it they are simply left out.

NEKO_CC       := build/sysroot/bin/neko-cc
LINUX_TESTS   := $(patsubst tests/linux/%.c,%,$(wildcard tests/linux/*.c))
LINUX_BINS    := $(if $(wildcard $(NEKO_CC)),$(patsubst %,$(BUILD)/linux/%,$(LINUX_TESTS)) $(BUILD)/linux/dyntest $(NV_TEST),)
# Dynamic linking: the loader (musl's libc.so) and the test library go to /lib.
LINUX_LIBS    := $(if $(wildcard build/sysroot/lib/libc.so),$(BUILD)/linux/lib/ld-musl-x86_64.so.1 $(BUILD)/linux/lib/libnekodyn.so,)

# Ported programs from build/sysroot/bin that go into /bin, and the CA bundle for HTTPS.
PORT_PROGRAMS := curl netsurf busybox
PORT_BINS     := $(wildcard $(patsubst %,build/sysroot/bin/%,$(PORT_PROGRAMS)))
PORT_CERTS    := $(wildcard build/sysroot/share/ssl/cert.pem)
PORT_NETSURF_RES := $(wildcard build/sysroot/share/netsurf)

ports:
	ports/musl.sh

ports-all:
	ports/busybox.sh
	ports/curl.sh
	ports/netsurf.sh

$(BUILD)/linux/lib/ld-musl-x86_64.so.1: build/sysroot/lib/libc.so
	@mkdir -p $(dir $@)
	llvm-strip -o $@ $<

$(BUILD)/linux/lib/libnekodyn.so: tests/linux/dynamic/nekodyn.c $(wildcard $(NEKO_CC))
	@mkdir -p $(dir $@)
	$(NEKO_CC) -O2 -fPIC -shared $< -o $@

$(BUILD)/linux/dyntest: tests/linux/dynamic/dyntest.c $(BUILD)/linux/lib/libnekodyn.so
	$(NEKO_CC) -O2 -dynamic $< -o $@ -L$(BUILD)/linux/lib -lnekodyn

$(BUILD)/linux/%: tests/linux/%.c $(wildcard $(NEKO_CC))
	@mkdir -p $(dir $@)
	$(NEKO_CC) -O2 -Wall $< -o $@ -lpthread
	llvm-strip $@

# ---------------------------------------------------------------- initrd
#
# A ustar archive, loaded by Limine as a module (boot/limine.conf) and unpacked into the VFS at boot:
# the programs in /bin plus the files under initrd/ (etc/motd, home/…). Deterministic: sorted, mtime 0.

INITRD_FILES := $(shell find initrd -type f 2>/dev/null)
USER_ROOTS   := $(wildcard $(patsubst %,user/%/root,$(USER_PROGRAMS)))
USER_ROOT_FILES := $(if $(USER_ROOTS),$(shell find $(USER_ROOTS) -type f))

# Optional, private image only. The default/NVIDIA initrds do not acquire Linux NVIDIA libraries.
.PHONY: nvidia-userspace
nvidia-userspace:
	@test -d build/nvidia-userspace-input/root && test -f build/nvidia-userspace-trust.json || { echo "Provide authorized files in build/nvidia-userspace-input/root and independent build/nvidia-userspace-trust.json (docs/NVIDIA.md)"; exit 1; }
	umask 077; $(MAKE) NVIDIA=1 BUILD=build/nvidia-userspace NV_PRIVATE_STACK=1 build/nvidia-userspace/drivers/nvidia.sys iso

ifeq ($(NV_PRIVATE_STACK),1)
ifneq ($(NVIDIA):$(BUILD),1:build/nvidia-userspace)
$(error NV_PRIVATE_STACK requires the isolated nvidia-userspace build)
endif
.PHONY: nvidia-private-overlay
nvidia-private-overlay:
	python3 -I scripts/nvidia-userspace.py
$(BUILD)/initrd.tar: nvidia-private-overlay
endif

# Separate user-owned EGL/Vulkan stack. Existing Vulkan image and pins remain untouched.
.PHONY: nvidia-gl-userspace
nvidia-gl-userspace:
	@test -d build/nvidia-gl-userspace-input/root && test -f build/nvidia-gl-userspace-trust.json || { echo "Provide authorized EGL/Vulkan files and independent build/nvidia-gl-userspace-trust.json" >&2; exit 1; }
	umask 077; $(MAKE) NVIDIA=1 BUILD=build/nvidia-gl-userspace NV_PRIVATE_GL_STACK=1 build/nvidia-gl-userspace/drivers/nvidia.sys iso

ifeq ($(NV_PRIVATE_GL_STACK),1)
ifneq ($(NVIDIA):$(BUILD),1:build/nvidia-gl-userspace)
$(error NV_PRIVATE_GL_STACK requires the isolated nvidia-gl-userspace build)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE)),)
$(error NV_PRIVATE_GL_STACK cannot combine with another special boot profile)
endif
ifneq ($(strip $(NV_FW_REJECTION)),)
$(error NV_PRIVATE_GL_STACK cannot include rejection firmware fixtures)
endif
ifeq ($(filter iso,$(MAKECMDGOALS)),)
$(error NV_PRIVATE_GL_STACK is for the ordinary private ISO only)
endif
ifneq ($(filter-out iso $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error NV_PRIVATE_GL_STACK cannot build a test ISO or unrelated target)
endif
.PHONY: nvidia-private-gl-overlay
nvidia-private-gl-overlay:
	python3 -I scripts/nvidia-userspace.py --with-gl
$(BUILD)/initrd.tar: nvidia-private-gl-overlay
endif

# Separate optional private desktop sidecar profile (both earlier private images remain unchanged).
.PHONY: nvidia-compose-userspace
nvidia-compose-userspace:
	@test -d build/nvidia-compose-userspace-input/root && test -f build/nvidia-compose-userspace-trust.json || { echo "Provide authorized Vulkan/EGL/compositor files and independent build/nvidia-compose-userspace-trust.json" >&2; exit 1; }
	umask 077; $(MAKE) NVIDIA=1 BUILD=build/nvidia-compose-userspace NV_PRIVATE_COMPOSE_STACK=1 build/nvidia-compose-userspace/drivers/nvidia.sys iso

ifeq ($(NV_PRIVATE_COMPOSE_STACK),1)
ifneq ($(NVIDIA):$(BUILD),1:build/nvidia-compose-userspace)
$(error NV_PRIVATE_COMPOSE_STACK requires isolated nvidia-compose-userspace build)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE)),)
$(error compositor private stack cannot combine with another profile)
endif
ifneq ($(strip $(NV_FW_REJECTION) $(DEADLINE_PROFILE)),)
$(error compositor private stack cannot include diagnostic boot profiles)
endif
ifeq ($(filter iso,$(MAKECMDGOALS)),)
$(error compositor private stack builds ordinary ISO only)
endif
ifneq ($(filter-out iso $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error compositor private stack cannot build test ISO)
endif
.PHONY: nvidia-private-compose-overlay
nvidia-private-compose-overlay:
	python3 -I scripts/nvidia-userspace.py --with-compositor
$(BUILD)/initrd.tar: nvidia-private-compose-overlay
endif

# Native App/WindowServer -> inherited shm -> Linux helper, explicitly no GPU API.
.PHONY: test-vkcompose-transport
test-vkcompose-transport:
	$(MAKE) NVIDIA=0 BUILD=build/vkcompose-transport NV_COMPOSE_IPC_SMOKE=1 test
	@for mode in bios uefi; do log=build/vkcompose-transport/test-$$mode.log; \
	    grep -aFq 'vkcompose: IPC-only verified native surfaces layers=2 overlap=192 pixels=4096' "$$log" && \
	    grep -aFq 'vkcompfixture: real App/WindowServer surfaces and IPC-only helper passed' "$$log" || exit 1; done
ifeq ($(NV_COMPOSE_IPC_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD):$(MAKECMDGOALS),0:build/vkcompose-transport:test)
$(error native compositor transport requires its isolated, non-NVIDIA integration test)
endif
ifeq ($(strip $(OVMF)),)
$(error native compositor transport requires both BIOS and UEFI)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE)),)
$(error compositor transport cannot load other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(NV_FW_REJECTION)),)
$(error compositor transport cannot combine with other diagnostic profiles)
endif
.PHONY: vkcompose-oss-overlay
vkcompose-oss-overlay:
	bash tests/drivers/nvidia/vkcompose-oss.sh --guest-overlay
$(BUILD)/initrd.tar: vkcompose-oss-overlay
endif

# Real, unmodified open glibc/loader; no vendor ICD. Independent of all regular ISO targets.
.PHONY: test-vulkan-loader test-nvidia-intel-iommu
test-vulkan-loader:
	$(MAKE) BUILD=build/vulkan-oss-loader NVIDIA=0 NV_LOADER_SMOKE=1 test
	@for mode in bios uefi; do log=build/vulkan-oss-loader/test-$$mode.log; \
	    grep -aFq 'vkprobe: OSS loader-only passed:' "$$log" && grep -aFq '[vkloader] guest exit 0' "$$log" || exit 1; done

# Real pinned OSS glibc + GLVND/EGL no-vendor dispatch in its own test-only image.
.PHONY: test-egl-loader
test-egl-loader:
	$(MAKE) BUILD=build/egl-oss-loader NVIDIA=0 NVIDIA_FW_DIR= NV_EGL_LOADER_SMOKE=1 test
	@for mode in bios uefi; do log=build/egl-oss-loader/test-$$mode.log; \
	    grep -aFq 'eglprobe: reached main' "$$log" && \
	    grep -aFq 'eglprobe: OSS loader-only passed: 1.5 libglvnd; empty extensions; no vendor display (EGL_BAD_PARAMETER), error reset' "$$log" && \
	    grep -aFq '[eglloader] guest exit 0' "$$log" || exit 1; done

ifeq ($(BUILD),build/egl-oss-loader)
ifneq ($(NV_EGL_LOADER_SMOKE),1)
$(error isolated egl-oss-loader build requires NV_EGL_LOADER_SMOKE=1)
endif
endif
ifeq ($(NV_EGL_LOADER_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD):$(MAKECMDGOALS),0:build/egl-oss-loader:test)
$(error EGL loader smoke requires its isolated non-NVIDIA integration test)
endif
ifeq ($(strip $(OVMF)),)
$(error EGL loader smoke requires both BIOS and UEFI)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE)),)
$(error EGL loader smoke cannot load other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error EGL loader smoke cannot combine with firmware or other diagnostic profiles)
endif
.PHONY: egl-oss-overlay
egl-oss-overlay:
	bash tests/drivers/nvidia/glprobe-oss.sh --guest-overlay
$(BUILD)/initrd.tar: egl-oss-overlay
endif

test-nvidia-intel-iommu:
	$(MAKE) BUILD=build/nvidia-intel-iommu NVIDIA=1 NVIDIA_FW_DIR= NV_DMAR_SMOKE=1 build/nvidia-intel-iommu/drivers/nvidia.sys check-nvidia test
	@for mode in bios uefi; do grep -aFq 'nvtest: verified DMA topology profile 1' "build/nvidia-intel-iommu/test-$$mode.log" || exit 1; done

# Real mixed low/high PMM inventory. Keep the standard test device list,
# only change Q35's actual memory placement in this isolated integration image.
override NV_MIXED_RAM_MACHINE := q35,max-ram-below-4g=512M
.PHONY: test-nvidia-mixed-ram
test-nvidia-mixed-ram:
	$(MAKE) BUILD=build/nvidia-mixed-ram NVIDIA=1 NVIDIA_FW_DIR= NV_MIXED_RAM_SMOKE=1 TEST_MACHINE='$(NV_MIXED_RAM_MACHINE)' TEST_MEMORY=1024M build/nvidia-mixed-ram/drivers/nvidia.sys check-nvidia test
	@set -eu; for mode in bios uefi; do log=build/nvidia-mixed-ram/test-$$mode.log; \
	    test "$$(grep -aFc 'nvtest: native below-4GiB CPU RAM status 2 (usable high RAM present; no DMA grant)' "$$log")" = 1; \
	    test "$$(grep -aFc '[nvidia] native below-4GiB CPU RAM whole-compound and scatter verified; usable high RAM present; no DMA grant' "$$log")" = 1; \
	    test "$$(grep -aFc '[nvidia] real PMM free RAM at/above 4GiB present after low-RAM check' "$$log")" = 1; \
	    if grep -aEq 'usable high RAM absent; no DMA grant|real PMM free RAM at/above 4GiB absent after low-RAM check' "$$log"; then exit 1; fi; done

ifeq ($(BUILD),build/nvidia-mixed-ram)
ifneq ($(NV_MIXED_RAM_SMOKE),1)
$(error isolated mixed-RAM build requires NV_MIXED_RAM_SMOKE=1)
endif
endif
ifeq ($(NV_MIXED_RAM_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD):$(TEST_MEMORY),1:build/nvidia-mixed-ram:1024M)
$(error mixed-RAM fixture requires its isolated 1024M NVIDIA integration test)
endif
ifneq ($(TEST_MACHINE),$(NV_MIXED_RAM_MACHINE))
$(error mixed-RAM fixture requires Q35 with 512M maximum low RAM)
endif
ifeq ($(strip $(OVMF)),)
$(error mixed-RAM fixture requires both BIOS and UEFI)
endif
ifeq ($(filter test,$(MAKECMDGOALS)),)
$(error mixed-RAM fixture requires the complete integration test)
endif
ifneq ($(filter-out test check-nvidia $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error mixed-RAM fixture cannot build an ordinary ISO or unrelated target)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE) $(NV_EGL_LOADER_SMOKE) $(NV_MMIO_SMOKE) $(NV_DMA_PREFLIGHT)),)
$(error mixed-RAM fixture cannot combine with other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error mixed-RAM fixture cannot include other diagnostic profiles or GPU firmware)
endif
ifneq ($(words $(QEMU)),1)
$(error mixed-RAM fixture requires one QEMU executable, not extra device flags)
endif
ifneq ($(filter-out undefined,$(foreach v,TEST_FLAGS TEST_DISK_FLAGS TEST_NV_BAR_FIXTURE TEST_DEADLINE_FLAGS TEST_MMIO_FLAGS TEST_NIC TEST_DISK TEST_FAT TEST_SATA TEST_NVME TEST_USB,$(origin $(v)))),)
$(error mixed-RAM fixture requires standard test devices and scratch disks)
endif
endif

# Actual nested conventional PCI fixture behind a PCIe root port and an
# independent unused sibling. The ordinary root pci-testdev remains unchanged.
override NV_PCI_ROUTE_DEVICES := -device pcie-root-port,bus=pcie.0,addr=0x8,id=route-root,slot=8,chassis=8 \
    -device pcie-pci-bridge,bus=route-root,addr=0x0,id=route-pci \
    -device pci-testdev,bus=route-pci,addr=0x1 \
    -device pcie-root-port,bus=pcie.0,addr=0x9,id=route-sibling,slot=9,chassis=9
.PHONY: test-nvidia-pci-route
test-nvidia-pci-route:
	$(MAKE) BUILD=build/nvidia-pci-route NVIDIA=1 NVIDIA_FW_DIR= NV_PCI_ROUTE_SMOKE=1 TEST_MACHINE=q35 TEST_MEMORY=256M build/nvidia-pci-route/drivers/nvidia.sys check-nvidia test
	@set -eu; for mode in bios uefi; do log=build/nvidia-pci-route/test-$$mode.log; \
	    test "$$(grep -aFc 'nvtest: native PCI upstream route status 2 (actual PCIe ancestor route; read-only, no DMA grant)' "$$log")" = 1; \
	    test "$$(grep -aFc 'nvtest: strict actual nested PCIe route and unrelated sibling denial verified' "$$log")" = 1; \
	    test "$$(grep -aFc '[nvidia] actual PCIe ancestor route and read-only host/bridge provenance verified; foreign reads rejected' "$$log")" = 2; \
	    if grep -aEq 'native PCI upstream route unavailable|actual flat PCI fixture host route verified' "$$log"; then exit 1; fi; done

ifeq ($(BUILD),build/nvidia-pci-route)
ifneq ($(NV_PCI_ROUTE_SMOKE),1)
$(error isolated PCI route build requires NV_PCI_ROUTE_SMOKE=1)
endif
endif
ifeq ($(NV_PCI_ROUTE_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD):$(TEST_MACHINE):$(TEST_MEMORY),1:build/nvidia-pci-route:q35:256M)
$(error PCI route fixture requires its isolated standard Q35 NVIDIA integration test)
endif
ifeq ($(strip $(OVMF)),)
$(error PCI route fixture requires both BIOS and UEFI)
endif
ifeq ($(filter test,$(MAKECMDGOALS)),)
$(error PCI route fixture requires the complete integration test)
endif
ifneq ($(filter-out test check-nvidia $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error PCI route fixture cannot build an ordinary ISO or unrelated target)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE) $(NV_EGL_LOADER_SMOKE) $(NV_MMIO_SMOKE) $(NV_DMA_PREFLIGHT) $(NV_MIXED_RAM_SMOKE)),)
$(error PCI route fixture cannot combine with other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error PCI route fixture cannot include other diagnostic profiles or GPU firmware)
endif
ifneq ($(words $(QEMU)),1)
$(error PCI route fixture requires one QEMU executable, not extra device flags)
endif
ifneq ($(filter-out undefined,$(foreach v,TEST_FLAGS TEST_DISK_FLAGS TEST_NV_BAR_FIXTURE TEST_DEADLINE_FLAGS TEST_MMIO_FLAGS TEST_NIC TEST_DISK TEST_FAT TEST_SATA TEST_NVME TEST_USB,$(origin $(v)))),)
$(error PCI route fixture requires only its own approved device chain and standard test devices)
endif
endif

# Isolated real negative/successful signed NVIDIA load lifecycle on the
# same standard no-GPU integration machine. No normal ISO/profile change.
.PHONY: test-nvidia-load-rollback
test-nvidia-load-rollback:
	$(MAKE) BUILD=build/nvidia-load-rollback NVIDIA=1 NVIDIA_FW_DIR= NV_LOAD_ROLLBACK_FIXTURE=1 TEST_MACHINE=q35 TEST_MEMORY=256M build/nvidia-load-rollback/drivers/nvidia.sys check-nvidia test
	@python3 -I scripts/check-nvidia-load-rollback.py build/nvidia-load-rollback/test-bios.log build/nvidia-load-rollback/test-uefi.log

ifeq ($(BUILD),build/nvidia-load-rollback)
ifneq ($(NV_LOAD_ROLLBACK_FIXTURE),1)
$(error isolated loader rollback build requires NV_LOAD_ROLLBACK_FIXTURE=1)
endif
endif
ifneq ($(strip $(NV_LOAD_ROLLBACK_FIXTURE)),)
ifneq ($(NV_LOAD_ROLLBACK_FIXTURE):$(NVIDIA):$(BUILD):$(TEST_MACHINE):$(TEST_MEMORY),1:1:build/nvidia-load-rollback:q35:256M)
$(error loader rollback fixture requires its isolated standard Q35 NVIDIA integration test)
endif
ifneq ($(MAKECMDGOALS),build/nvidia-load-rollback/drivers/nvidia.sys check-nvidia test)
$(error loader rollback fixture requires module build/check and complete test, not an ordinary ISO)
endif
ifeq ($(strip $(OVMF)),)
$(error loader rollback fixture requires both BIOS and UEFI)
endif
ifneq ($(words $(OVMF)),1)
$(error loader rollback fixture requires one UEFI firmware pathname)
endif
# The ordinary recipe passes OVMF unquoted. Restrict this isolated
# profile to one actual safe absolute filename, never extra argv.
ifneq ($(shell p='$(subst ','"'"',$(OVMF))'; printf '%s' "$$p" | grep -Eq '^/[A-Za-z0-9_./+-]+$$' && test -f "$$p" && test -r "$$p" && test -s "$$p" && printf yes),yes)
$(error loader rollback fixture requires readable nonempty UEFI firmware file)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE) $(NV_EGL_LOADER_SMOKE) $(NV_MMIO_SMOKE) $(NV_DMA_PREFLIGHT) $(NV_MIXED_RAM_SMOKE) $(NV_PCI_ROUTE_SMOKE)),)
$(error loader rollback fixture cannot combine with other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(PANIC_EARLY_PROFILE) $(EDU_IRQ_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error loader rollback fixture cannot include other diagnostic profiles or GPU firmware)
endif
ifneq ($(words $(QEMU)),1)
$(error loader rollback fixture requires one QEMU executable, not additional flags)
endif
ifneq ($(filter-out undefined,$(foreach v,TEST_FLAGS TEST_DISK_FLAGS TEST_NV_BAR_FIXTURE TEST_DEADLINE_FLAGS TEST_MMIO_FLAGS TEST_NIC TEST_DISK TEST_FAT TEST_SATA TEST_NVME TEST_USB,$(origin $(v)))),)
$(error loader rollback fixture requires default integration devices and scratch disks)
endif
ifneq ($(origin KERNEL_FLAGS),file)
$(error loader rollback fixture requires project kernel compilation flags)
endif
$(BUILD)/kernel/runtime/src/arch/x86_64/drivers.cpp.o: private KERNEL_FLAGS += -DNEKO_NV_LOAD_ROLLBACK_FIXTURE=1
# Keep all standard test devices and scratch disks, but force the dedicated
# emulator invocation to be TCG and not inherit a user's QEMU configuration.
test: private TEST_FLAGS += -accel tcg -no-user-config -monitor none
endif

# Writable MMIO is enabled at compile time only for the tightly gated,
# non-NVIDIA boot fixture. No real GPU, pass-through, or normal ISO target.
.PHONY: test-owned-mmio
test-owned-mmio:
	$(MAKE) BUILD=build/nvidia-owned-mmio NVIDIA=0 NVIDIA_FW_DIR= NV_MMIO_SMOKE=1 TEST_MACHINE=q35 test
	@set -eu; bios=build/nvidia-owned-mmio/test-bios.log; uefi=build/nvidia-owned-mmio/test-uefi.log; \
	    positive='[owned-mmio] fixture BAR0 UC RW NX, benign count 0->1, strict teardown verified'; \
	    deny='[owned-mmio] firmware BME active; writable map denied'; \
	    test "$$(grep -aFc "$$positive" "$$bios")" = 1; \
	    test "$$(grep -aFc "$$deny" "$$bios")" = 0; \
	    test "$$(grep -aFc "$$deny" "$$uefi")" = 1; \
	    test "$$(grep -aFc "$$positive" "$$uefi")" = 0; \
	    ! grep -aFq '[owned-mmio] FAIL:' "$$bios" "$$uefi"

ifeq ($(BUILD),build/nvidia-owned-mmio)
ifneq ($(NV_MMIO_SMOKE),1)
$(error isolated owned-MMIO build requires NV_MMIO_SMOKE=1)
endif
endif
ifeq ($(NV_MMIO_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD):$(MAKECMDGOALS):$(TEST_MACHINE),0:build/nvidia-owned-mmio:test:q35)
$(error owned-MMIO fixture requires the isolated non-NVIDIA q35 integration test)
endif
ifeq ($(strip $(OVMF)),)
$(error owned-MMIO fixture requires both BIOS and UEFI)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE) $(NV_EGL_LOADER_SMOKE)),)
$(error owned-MMIO fixture cannot combine with other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error owned-MMIO fixture cannot include other diagnostic profiles or GPU firmware)
endif
# Never silently accept a caller-supplied QEMU device list, additional test
# flags, or custom disk paths in the sole writable fixture profile.
ifneq ($(filter-out undefined,$(foreach v,TEST_FLAGS TEST_DISK_FLAGS TEST_NV_BAR_FIXTURE TEST_DEADLINE_FLAGS TEST_MMIO_FLAGS TEST_NIC TEST_DISK TEST_FAT TEST_SATA TEST_NVME TEST_USB,$(origin $(v)))),)
$(error owned-MMIO fixture requires default test devices and scratch disks)
endif
KERNEL_FLAGS += -DNEKO_MMIO_FIXTURE=1
endif

# Distinct stock-QEMU run without a display device: actual, passive PCI fixture only.
.PHONY: test-nvidia-headless-reservation
test-nvidia-headless-reservation:
	$(MAKE) BUILD=build/nvidia-headless-reservation NVIDIA=1 NVIDIA_FW_DIR= NV_HEADLESS_SMOKE=1 build/nvidia-headless-reservation/drivers/nvidia.sys check-nvidia test
	@for mode in bios uefi; do log=build/nvidia-headless-reservation/test-$$mode.log; \
	    profile=$$(if [ $$mode = bios ]; then echo 1; else echo 2; fi); \
	    grep -aFq "nvtest: verified PCI reservation profile $$profile (no DMA or IRQ grant)" "$$log" && \
	    grep -aFq "nvtest: firmware boot type $$(if [ $$mode = bios ]; then echo 0; else echo 2; fi)" "$$log" || exit 1; \
	    if [ $$mode = uefi ]; then grep -aFq '[nvidia] headless fixture firmware BME set; preattach denied, command unchanged' "$$log" || exit 1; fi; done

ifeq ($(NV_HEADLESS_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD),1:build/nvidia-headless-reservation)
$(error NV_HEADLESS_SMOKE requires isolated test-nvidia-headless-reservation build)
endif
ifeq ($(strip $(OVMF)),)
$(error test-nvidia-headless-reservation requires both BIOS and UEFI)
endif
ifneq ($(strip $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error headless reservation test must not load firmware)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_DMAR_SMOKE) $(NV_LOADER_SMOKE)),)
$(error headless reservation test cannot be combined with other profiles)
endif
ifeq ($(filter test,$(MAKECMDGOALS)),)
$(error headless reservation profile is test-only)
endif
ifneq ($(filter-out test check-nvidia $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error headless reservation profile cannot create a normal ISO)
endif
endif

# Isolated HPET deadline service diagnostics; ordinary test/ISO never programs it.
deadline_comma := ,
.PHONY: test-hpet-deadline test-deadline-positive test-deadline-no-fsb test-deadline-absent
test-hpet-deadline:
	$(MAKE) test-deadline-positive
	$(MAKE) test-deadline-no-fsb
	$(MAKE) test-deadline-absent

test-deadline-positive test-deadline-no-fsb test-deadline-absent:
	@test -n "$(OVMF)" || { echo "HPET deadline profiles require BIOS + UEFI" >&2; exit 1; }
	$(MAKE) BUILD=$(patsubst test-%,build/%,$@) NVIDIA=0 NVIDIA_FW_DIR= \
	    DEADLINE_PROFILE=$(if $(filter test-deadline-positive,$@),deadline-test,$(if $(filter test-deadline-no-fsb,$@),deadline-no-fsb-test,deadline-absent-test)) \
	    TEST_MACHINE=$(if $(filter test-deadline-absent,$@),q35$(deadline_comma)hpet=off,q35) test
	@for mode in bios uefi; do log="$(patsubst test-%,build/%,$@)/test-$$mode.log"; \
	    grep -aFq '$(if $(filter test-deadline-positive,$@),deadline-test,$(if $(filter test-deadline-no-fsb,$@),deadline-no-fsb-test,deadline-absent-test)): PASS' "$$log" && \
	    grep -aFq 'deadline: HPET probe result=$(if $(filter test-deadline-positive,$@),0,$(if $(filter test-deadline-no-fsb,$@),2,1))' "$$log" || exit 1; \
	    $(if $(filter test-deadline-positive,$@),grep -aEq 'deadline-test: measured period fs=.* callbacks=4' "$$log" || exit 1;,true;) done

ifneq ($(strip $(DEADLINE_PROFILE)),)
ifeq ($(DEADLINE_PROFILE),deadline-test)
ifneq ($(BUILD):$(TEST_MACHINE),build/deadline-positive:q35)
$(error invalid positive HPET profile)
endif
else ifeq ($(DEADLINE_PROFILE),deadline-no-fsb-test)
ifneq ($(BUILD):$(TEST_MACHINE),build/deadline-no-fsb:q35)
$(error invalid no-FSB HPET profile)
endif
else ifeq ($(DEADLINE_PROFILE),deadline-absent-test)
ifneq ($(BUILD):$(TEST_MACHINE),build/deadline-absent:q35$(deadline_comma)hpet=off)
$(error invalid absent HPET profile)
endif
else
$(error invalid DEADLINE_PROFILE)
endif
ifneq ($(NVIDIA):$(MAKECMDGOALS),0:test)
$(error HPET deadline profile is a dedicated non-NVIDIA test ISO only)
endif
ifeq ($(strip $(OVMF)),)
$(error HPET deadline profile requires BIOS + UEFI)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE)),)
$(error HPET deadline profile cannot mix with another special boot profile)
endif
endif

# Optional rejection regressions. Never change the ordinary NVIDIA image or its expected mask.
.PHONY: test-nvidia-fw-rejection test-nvidia-reject-gsp test-nvidia-reject-ucodes
test-nvidia-fw-rejection:
	$(MAKE) test-nvidia-reject-gsp
	$(MAKE) test-nvidia-reject-ucodes

test-nvidia-reject-gsp test-nvidia-reject-ucodes:
	@test -n "$(NVIDIA_FW_DIR)" || { echo "Provide project-local original verified NVIDIA_FW_DIR" >&2; exit 1; }
	@test -n "$(OVMF)" || { echo "Firmware-rejection tests require OVMF (BIOS + UEFI)" >&2; exit 1; }
	python3 -I tests/drivers/nvidia/fw-rejection-fixture.py $(patsubst test-nvidia-reject-%,%,$@) "$(NVIDIA_FW_DIR)"
	$(MAKE) NVIDIA=1 BUILD=$(patsubst test-%,build/%,$@) NV_FW_REJECTION=$(if $(filter test-nvidia-reject-gsp,$@),1,2) \
	    NVIDIA_FW_DIR=$(abspath build/nvidia-fw-rejection-fixtures/$(patsubst test-nvidia-reject-%,%,$@)) \
	    $(patsubst test-%,build/%,$@)/drivers/nvidia.sys check-nvidia test
	@for mode in bios uefi; do log="$(patsubst test-%,build/%,$@)/test-$$mode.log"; \
	    grep -aFq 'nvtest: verified firmware rejection $(if $(filter test-nvidia-reject-gsp,$@),gsp mask=2 gsp=0 ucodes=1,ucodes mask=1 gsp=1 ucodes=0)' "$$log" && \
	    grep -aFq "nvtest: firmware boot type $$(if [ $$mode = bios ]; then echo 0; else echo 2; fi)" "$$log" || exit 1; done

ifneq ($(strip $(NV_FW_REJECTION)),)
ifneq ($(NV_FW_REJECTION),1)
ifneq ($(NV_FW_REJECTION),2)
$(error invalid NV_FW_REJECTION)
endif
endif
NV_REJECT_LABEL := $(if $(filter 1,$(NV_FW_REJECTION)),gsp,ucodes)
ifneq ($(NVIDIA):$(BUILD):$(abspath $(NVIDIA_FW_DIR)),1:build/nvidia-reject-$(NV_REJECT_LABEL):$(abspath build/nvidia-fw-rejection-fixtures/$(NV_REJECT_LABEL)))
$(error NV_FW_REJECTION is restricted to its isolated, expendable test fixture)
endif
ifeq ($(strip $(OVMF)),)
$(error test-nvidia-fw-rejection requires both BIOS and UEFI)
endif
ifeq ($(filter test,$(MAKECMDGOALS)),)
$(error NV_FW_REJECTION can only build and run the dedicated test ISO)
endif
ifneq ($(filter-out test check-nvidia $(BUILD)/drivers/nvidia.sys,$(MAKECMDGOALS)),)
$(error NV_FW_REJECTION cannot build an ordinary ISO or unrelated target)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_DMAR_SMOKE) $(NV_LOADER_SMOKE)),)
$(error NV_FW_REJECTION cannot be mixed with another special boot profile)
endif
endif

ifeq ($(NV_DMAR_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD),1:build/nvidia-intel-iommu)
$(error NV_DMAR_SMOKE requires the isolated test-nvidia-intel-iommu build)
endif
ifeq ($(strip $(OVMF)),)
$(error test-nvidia-intel-iommu requires OVMF and both BIOS/UEFI results)
endif
endif

ifeq ($(NV_LOADER_SMOKE),1)
ifneq ($(NVIDIA):$(BUILD),0:build/vulkan-oss-loader)
$(error NV_LOADER_SMOKE requires the isolated test-vulkan-loader build)
endif
ifeq ($(strip $(OVMF)),)
$(error test-vulkan-loader requires OVMF and both BIOS/UEFI results)
endif
$(BUILD)/kernel/runtime/src/core/linux.cpp.o: private KERNEL_FLAGS += -DNEKO_VKPROBE_VM_TRACE
.PHONY: vulkan-oss-overlay
vulkan-oss-overlay:
	bash tests/drivers/nvidia/vkprobe-oss.sh --guest-overlay
$(BUILD)/initrd.tar: vulkan-oss-overlay
endif

initrd: $(BUILD)/initrd.tar

$(BUILD)/initrd.tar: $(DRIVER_FILES) $(DRIVER_LICENSES) $(NV_FIRMWARE) $(USER_BINS) $(LINUX_BINS) $(LINUX_LIBS) $(PORT_BINS) $(PORT_CERTS) $(INITRD_FILES) $(USER_ROOT_FILES) $(FONT)
	rm -rf $(BUILD)/initrd_root
	mkdir -p $(BUILD)/initrd_root/bin
	$(if $(INITRD_FILES),cp -r initrd/. $(BUILD)/initrd_root/)
	$(foreach r,$(USER_ROOTS),cp -r $(r)/. $(BUILD)/initrd_root/;)
	mkdir -p $(BUILD)/initrd_root/lib/drivers
	cp $(DRIVER_FILES) $(BUILD)/initrd_root/lib/drivers/
	$(if $(NV_FIRMWARE),mkdir -p $(BUILD)/initrd_root/lib/firmware/nvidia/$(NV_VERSION) && cp $(NV_FIRMWARE) $(BUILD)/initrd_root/lib/firmware/nvidia/$(NV_VERSION)/)
	$(if $(DRIVER_LICENSES),mkdir -p $(BUILD)/initrd_root/usr/share/licenses && cp $(DRIVER_LICENSES) $(BUILD)/initrd_root/usr/share/licenses/)
	mkdir -p $(BUILD)/initrd_root/usr/share/fonts && cp $(FONT) $(BUILD)/initrd_root/usr/share/fonts/
	$(if $(USER_BINS),cp $(USER_BINS) $(BUILD)/initrd_root/bin/)
	$(if $(LINUX_BINS),cp $(LINUX_BINS) $(BUILD)/initrd_root/bin/)
	$(if $(LINUX_LIBS),mkdir -p $(BUILD)/initrd_root/lib && cp $(LINUX_LIBS) $(BUILD)/initrd_root/lib/)
	$(foreach b,$(PORT_BINS),llvm-strip -o $(BUILD)/initrd_root/bin/$(notdir $(b)) $(b);)
	$(if $(PORT_CERTS),mkdir -p $(BUILD)/initrd_root/etc/ssl && cp $(PORT_CERTS) $(BUILD)/initrd_root/etc/ssl/cert.pem)
	$(if $(PORT_NETSURF_RES),mkdir -p $(BUILD)/initrd_root/usr/share && cp -r $(PORT_NETSURF_RES) $(BUILD)/initrd_root/usr/share/netsurf)
	$(if $(filter 1,$(NV_DMAR_SMOKE)),mkdir -p $(BUILD)/initrd_root/etc && printf 'Intel DMAR integration fixture only\n' > $(BUILD)/initrd_root/etc/nvidia-intel-dmar-test)
	$(if $(NV_REJECT_LABEL),mkdir -p $(BUILD)/initrd_root/etc && printf 'NVIDIA rejection fixture only\n' > $(BUILD)/initrd_root/etc/nvidia-fw-reject-$(NV_REJECT_LABEL)-test)
	$(if $(filter 1,$(NV_HEADLESS_SMOKE)),mkdir -p $(BUILD)/initrd_root/etc && printf 'Headless PCI fixture only\n' > $(BUILD)/initrd_root/etc/nvidia-headless-reservation-test)
	$(if $(filter 1,$(NV_MIXED_RAM_SMOKE)),mkdir -p $(BUILD)/initrd_root/etc && printf 'Mixed native RAM fixture only\n' > $(BUILD)/initrd_root/etc/nvidia-mixed-ram-test)
	$(if $(filter 1,$(NV_PCI_ROUTE_SMOKE)),mkdir -p $(BUILD)/initrd_root/etc && printf 'Nested PCI route fixture only\n' > $(BUILD)/initrd_root/etc/nvidia-pci-route-test)
	tar --format=ustar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf $@ -C $(BUILD)/initrd_root .
	$(if $(filter 1,$(NV_PRIVATE_STACK)),tar --concatenate --file=$@ build/nvidia-userspace-overlay.tar)
	$(if $(filter 1,$(NV_PRIVATE_GL_STACK)),tar --concatenate --file=$@ build/nvidia-gl-userspace-overlay.tar)
	$(if $(filter 1,$(NV_PRIVATE_COMPOSE_STACK)),tar --concatenate --file=$@ build/nvidia-compose-userspace-overlay.tar)
	$(if $(filter 1,$(NV_LOADER_SMOKE)),tar --concatenate --file=$@ build/vkprobe-oss/guest-overlay.tar)
	$(if $(filter 1,$(NV_COMPOSE_IPC_SMOKE)),tar --concatenate --file=$@ build/vkcompose-oss/guest-overlay.tar)
	$(if $(filter 1,$(NV_EGL_LOADER_SMOKE)),tar --concatenate --file=$@ build/glprobe-oss/guest-overlay.tar && python3 -I tests/drivers/nvidia/glprobe-oss-check.py build/glprobe-oss/guest-overlay.tar $@)
	@echo "initrd: $@ ($$(du -h $@ | cut -f1), $$(tar -tf $@ | wc -l) entries)"

$(BUILD)/limine.conf: boot/limine.conf
	@mkdir -p $(BUILD)
	cp boot/limine.conf $@

# ---------------------------------------------------------------- host build

host: $(BUILD)/host/nekotia-host

$(BUILD)/host/nekotia-host: $(HOST_OBJS)
	$(CXX) $(HOST_SAN) $^ -o $@

$(BUILD)/host/%.cpp.o: %.cpp $(GEN_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_FLAGS) -c $< -o $@

$(BUILD)/host/%.S.o: %.S $(FONT)
	@mkdir -p $(dir $@)
	$(CXX) -c $< -o $@

$(BUILD)/host/gen.o: $(GEN_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_FLAGS) -c $< -o $@

run-host: $(BUILD)/host/nekotia-host
	NEKO_HOST_FB=$(BUILD)/host/framebuffer.ppm $<

# ---------------------------------------------------------------- ISO + QEMU

iso: $(BUILD)/nekotia.iso

# $(call make-iso,<limine.conf>,<output.iso>,<staging dir>)
define make-iso
	@test -n "$(LIMINE_DIR)" || { echo "Limine not found: install it (scripts/setup-arch.sh) or run scripts/fetch-limine.sh"; exit 1; }
	rm -rf $(3)
	mkdir -p $(3)/boot/limine $(3)/EFI/BOOT
	cp $(BUILD)/nekotia.elf $(BUILD)/initrd.tar $(3)/boot/
	cp $(1) $(3)/boot/limine/limine.conf
	cp $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin $(LIMINE_DIR)/limine-uefi-cd.bin $(3)/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI $(3)/EFI/BOOT/
	$(XORRISO) -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 \
		-boot-info-table -hfsplus -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label $(3) -o $(2) 2>/dev/null
	$(LIMINE) bios-install $(2) 2>/dev/null
	@echo "iso: $(2)"
endef

$(BUILD)/nekotia.iso: $(BUILD)/nekotia.elf $(BUILD)/limine.conf $(BUILD)/initrd.tar
	$(call make-iso,$(BUILD)/limine.conf,$@,$(BUILD)/iso_root)

# Same kernel, but the command line says `test`: the kernel runs its self tests and leaves QEMU
# through the isa-debug-exit device (exit status 1 = all passed, 3 = failures).
$(BUILD)/nekotia-test.iso: $(BUILD)/nekotia.elf $(BUILD)/limine.conf $(BUILD)/initrd.tar
	sed 's/^\( *cmdline:\).*/\1 test$(if $(DEADLINE_PROFILE), $(DEADLINE_PROFILE))$(if $(filter 1,$(NV_MMIO_SMOKE)), owned-mmio-test)/' $(BUILD)/limine.conf > $(BUILD)/limine-test.conf
	$(call make-iso,$(BUILD)/limine-test.conf,$@,$(BUILD)/iso_root_test)

# Separate signed native fixture for the real non-returning single-CPU panic.
# No ordinary test exit, scratch disks, NIC, passthrough or timeout-as-pass alone.
.PHONY: test-panic-early
test-panic-early:
	$(MAKE) BUILD=build/panic-early-fixture NVIDIA=0 NVIDIA_FW_DIR= PANIC_EARLY_PROFILE=1 panic-early-run

ifeq ($(BUILD),build/panic-early-fixture)
ifneq ($(PANIC_EARLY_PROFILE),1)
$(error isolated panic-early-fixture build requires PANIC_EARLY_PROFILE=1)
endif
endif
ifneq ($(strip $(PANIC_EARLY_PROFILE)),)
ifneq ($(PANIC_EARLY_PROFILE):$(NVIDIA):$(BUILD):$(MAKECMDGOALS),1:0:build/panic-early-fixture:panic-early-run)
$(error panic fixture requires its isolated non-NVIDIA fatal-run target)
endif
ifeq ($(strip $(OVMF)),)
$(error panic fixture requires both BIOS and UEFI)
endif
ifneq ($(words $(QEMU)),1)
$(error panic fixture requires one QEMU executable, not additional flags)
endif
ifneq ($(filter 1,$(NV_PRIVATE_STACK) $(NV_PRIVATE_GL_STACK) $(NV_PRIVATE_COMPOSE_STACK) $(NV_DMAR_SMOKE) $(NV_HEADLESS_SMOKE) $(NV_LOADER_SMOKE) $(NV_COMPOSE_IPC_SMOKE) $(NV_EGL_LOADER_SMOKE) $(NV_MMIO_SMOKE) $(NV_DMA_PREFLIGHT) $(NV_MIXED_RAM_SMOKE) $(NV_PCI_ROUTE_SMOKE)),)
$(error panic fixture cannot combine with other special/private stacks)
endif
ifneq ($(strip $(DEADLINE_PROFILE) $(EDU_IRQ_PROFILE) $(NV_FW_REJECTION) $(NVIDIA_FW_DIR)),)
$(error panic fixture cannot include other diagnostic profiles or GPU firmware)
endif
KERNEL_FLAGS += -DNEKO_PANIC_EARLY_FIXTURE=1

$(BUILD)/nekotia-panic-test.iso: $(BUILD)/nekotia.elf $(BUILD)/limine.conf $(BUILD)/initrd.tar
	sed 's/^\( *cmdline:\).*/\1 test panic-early-test nosound/' $(BUILD)/limine.conf > $(BUILD)/limine-panic-test.conf
	$(call make-iso,$(BUILD)/limine-panic-test.conf,$@,$(BUILD)/iso_root_panic_test)

.PHONY: panic-early-run
panic-early-run: $(BUILD)/nekotia-panic-test.iso
	@test -r "$(OVMF)" || { echo "panic fixture: OVMF firmware unavailable" >&2; exit 1; }
	@set -eu; result=0; for mode in bios uefi; do \
	  log="$(BUILD)/panic-$$mode.log"; set --; \
	  if [ "$$mode" = uefi ]; then set -- -bios "$(OVMF)"; fi; \
	  echo "== intentional native fatal diagnostic ($$mode, one CPU)"; status=0; \
	  timeout --kill-after=5s 25s $(QEMU) -M q35 -accel tcg -cpu qemu64,+smep,+smap -smp 1 -m 256M \
	    -vga none -display none -monitor none -serial stdio -nic none -no-reboot -no-shutdown \
	    -boot d -cdrom "$<" "$$@" > "$$log" 2>&1 || status=$$?; \
	  printf '%s\n' "$$status" > "$(BUILD)/panic-$$mode.exit-status"; \
	  if [ "$$status" = 124 ] && awk '{sub(/\r$$/, ""); if ($$0 == "[serial] native UART TX probe") {n[1]++; p[1]=NR} if ($$0 == "[serial] local TX drain verified (not receiver)") {n[2]++; p[2]=NR} if ($$0 == "[drivers] /lib/drivers/platform.drv verified and loaded") {n[3]++; p[3]=NR} else if ($$0 ~ /^\[drivers\]/) bad=1; if ($$0 == "[neko] SMP: 1 of 1 CPU(s) online") {n[4]++; p[4]=NR} if ($$0 == "[panic-fixture] invoking intentional kernel panic") {n[5]++; p[5]=NR} if ($$0 == "[panic-early] STOP 0x000000E2") {n[6]++; p[6]=NR} else if ($$0 ~ /^\[panic-early\]/) bad=1; if ($$0 ~ /^\[panic-fixture\] REFUSED:/ || $$0 ~ /^selftest:/) bad=1; gsub(/\033\[[0-9;]*[a-zA-Z]/, ""); if ($$0 ~ /^ +STOP 0x000000E2 +KERNEL_PANIC *$$/) {n[7]++; p[7]=NR} if ($$0 ~ /^ +message +intentional early serial diagnostic test *$$/) {n[8]++; p[8]=NR} if ($$0 ~ /^ +Hold R for 3 seconds to reboot\.  Report the STOP code and the call stack;/) {n[9]++; p[9]=NR}} END {for (i=1;i<=9;i++) if (n[i]!=1 || (i>1 && p[i]<=p[i-1])) bad=1; exit !!bad}' "$$log"; then \
	    echo "panic fixture ($$mode): measured intentional fatal report and bounded non-return (timeout 124; not ordinary selftest success)"; \
	  else result=1; echo "panic fixture ($$mode): FAILED (status $$status, log: $$log)" >&2; fi; done; exit "$$result"
endif

# Disks: `make run` attaches build/disk.img (created once, kept between runs) as /dev/vda;
# `make test` a fresh scratch disk the self test writes to.
DISK       ?= $(BUILD)/disk.img
DISK_SIZE  ?= 64M
DISK_FLAGS  = -drive file=$(DISK),if=none,id=disk0,format=raw -device virtio-blk-pci,drive=disk0 $(NET_FLAGS)
# Network: QEMU's user-mode network (10.0.2.0/24: gateway .2, DNS .3, DHCP gives .15). Host port 8080
# reaches port 80 inside (the HTTP server), `ssh`-free and no root needed.
NET_FLAGS  ?= -netdev user,id=net0,hostfwd=tcp::8080-:80,hostfwd=udp::5555-:5555 -device virtio-net-pci,netdev=net0 $(USB_FLAGS)
# USB: an xHCI controller with a keyboard — typing in the QEMU window goes through the USB driver.
# (USB_FLAGS="… -device usb-mouse,bus=xhci.0" adds a mouse; QEMU then grabs the pointer on click.)
USB_FLAGS  ?= -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 $(POINTER_FLAGS)
# Pointer for the desktop (nekowm): a virtio tablet follows the host cursor without grabbing it.
POINTER_FLAGS ?= -device virtio-tablet-pci
TEST_DISK  := $(BUILD)/test-disk.img
TEST_FAT   := $(BUILD)/test-fat.img
TEST_SATA  := $(BUILD)/test-sata.img
TEST_NVME  := $(BUILD)/test-nvme.img
TEST_USB   := $(BUILD)/test-usb.img

$(DISK):
	@mkdir -p $(dir $@)
	truncate -s $(DISK_SIZE) $@

TEST_MEMORY ?= 256M
TEST_MACHINE ?= q35
TEST_FLAGS ?= -M $(TEST_MACHINE) -cpu qemu64,+smep,+smap -m $(TEST_MEMORY) -smp 4 -display none -serial stdio -no-reboot \
              -audiodev none,id=snd0 -device ich9-intel-hda -device hda-output,audiodev=snd0 \
              -device isa-debug-exit,iobase=0xf4,iosize=0x04
# A BAR with no driver to race or display to corrupt. Never attaches on a normal boot.
TEST_NV_BAR_FIXTURE = $(if $(filter 1,$(NVIDIA)),$(if $(filter 1,$(NV_PCI_ROUTE_SMOKE)),$(NV_PCI_ROUTE_DEVICES),-device pci-testdev)) $(if $(filter 1,$(NV_DMAR_SMOKE)),-device intel-iommu) $(if $(filter 1,$(NV_HEADLESS_SMOKE)),-vga none)
TEST_DEADLINE_FLAGS = $(if $(DEADLINE_PROFILE),-accel tcg $(if $(filter deadline-test,$(DEADLINE_PROFILE)),-global hpet.msi=on,$(if $(filter deadline-no-fsb-test,$(DEADLINE_PROFILE)),-global hpet.msi=off)))
TEST_MMIO_FLAGS = $(if $(filter 1,$(NV_MMIO_SMOKE)),-accel tcg -vga none -device pci-testdev)
TEST_TIMEOUT ?= 60
# TEST_NIC=rtl8139 exercises the Realtek C+ DMA rings.
TEST_NIC ?= virtio-net-pci

# vda: raw sectors for the block tests; vdb: formatted as FAT32 by the self test (needs ≥ 33 MiB);
# sda: a SATA disk on the q35 AHCI controller (the boot CD is cd0 on the same controller); nvme0n1: NVMe.
TEST_DISK_FLAGS = -drive file=$(TEST_DISK),if=none,id=disk0,format=raw -device virtio-blk-pci,drive=disk0 \
                  -drive file=$(TEST_FAT),if=none,id=disk1,format=raw -device virtio-blk-pci,drive=disk1 \
                  -drive file=$(BUILD)/test-ext2.img,if=none,id=disk2,format=raw,readonly=on -device virtio-blk-pci,drive=disk2 \
                  -drive file=$(BUILD)/test-ext4.img,if=none,id=disk3,format=raw,readonly=on -device virtio-blk-pci,drive=disk3 \
                  -drive file=$(TEST_SATA),if=none,id=sata0,format=raw -device ide-hd,drive=sata0,bus=ide.0 \
                  -drive file=$(TEST_NVME),if=none,id=nvme0,format=raw -device nvme,serial=nekotia-test,drive=nvme0 \
                  -netdev user,id=net0 -device $(TEST_NIC),netdev=net0 \
                  -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-hub,bus=xhci.0,port=2 \
                  -device usb-mouse,bus=xhci.0,port=2.1 \
                  -drive file=$(TEST_USB),if=none,id=stick0,format=raw -device usb-storage,bus=xhci.0,port=2.2,drive=stick0

# The private host backend exercises the same bounded UART transmit loop.
.PHONY: test-serial-tx
test-serial-tx: $(BUILD)/host/serial-tx-test
	@"$<"

$(BUILD)/host/serial-tx-test: tests/drivers/serial_tx_test.cpp runtime/src/arch/x86_64/serial_tx_internal.hpp runtime/include/neko/serial.hpp runtime/include/neko/types.hpp
	@mkdir -p "$(@D)"
	$(CXX) -std=c++20 -O2 -DNEKO_HOSTED=1 -Iruntime/include -Wall -Wextra -Werror "$<" -o "$@"

test: $(BUILD)/nekotia-test.iso test-serial-tx
	@rm -f $(TEST_DISK) $(TEST_FAT); truncate -s 8M $(TEST_DISK); truncate -s 64M $(TEST_FAT); rm -f $(TEST_SATA) $(TEST_NVME); truncate -s 8M $(TEST_SATA); truncate -s 8M $(TEST_NVME); rm -f $(TEST_USB); truncate -s 8M $(TEST_USB); scripts/make-ext-images.sh $(BUILD) >/dev/null
	@echo "== QEMU (BIOS)"; timeout $(TEST_TIMEOUT) $(QEMU) $(TEST_FLAGS) $(TEST_NV_BAR_FIXTURE) $(TEST_DEADLINE_FLAGS) $(TEST_MMIO_FLAGS) $(TEST_DISK_FLAGS) -cdrom $< > $(BUILD)/test-bios.log 2>&1; \
	  status=$$?; sed 's/\x1b\[[0-9;]*[a-zA-Z]//g' $(BUILD)/test-bios.log | grep -aE '^(  (ok|FAIL)|selftest)'; \
	  if [ $$status -ne 1 ]; then echo "test (BIOS): FAILED (status $$status, log: $(BUILD)/test-bios.log)"; exit 1; fi
	@if [ -n "$(OVMF)" ]; then echo "== QEMU (UEFI)"; timeout $(TEST_TIMEOUT) $(QEMU) $(TEST_FLAGS) $(TEST_NV_BAR_FIXTURE) $(TEST_DEADLINE_FLAGS) $(TEST_MMIO_FLAGS) $(TEST_DISK_FLAGS) -bios $(OVMF) -cdrom $< > $(BUILD)/test-uefi.log 2>&1; \
	  status=$$?; sed 's/\x1b\[[0-9;]*[a-zA-Z]//g' $(BUILD)/test-uefi.log | grep -aE '^selftest'; \
	  if [ $$status -ne 1 ]; then echo "test (UEFI): FAILED (status $$status, log: $(BUILD)/test-uefi.log)"; exit 1; fi; fi
	@set -eu; for mode in bios $(if $(OVMF),uefi); do log="$(BUILD)/test-$$mode.log"; \
	  awk '{sub(/\r$$/, ""); if ($$0 == "[serial] native UART TX probe") { probes++; first=NR; } if ($$0 == "[serial] local TX drain verified (not receiver)") { drains++; second=NR; }} END {exit !(probes == 1 && drains == 1 && first < second)}' "$$log" || { echo "test ($$mode): FAILED (missing, duplicate or unordered UART TX/drain evidence, log: $$log)"; exit 1; }; done
	@echo "== FAT32 image written by the kernel (scripts/fatcheck.py)"; python3 -I scripts/fatcheck.py $(TEST_FAT) | tail -4 && \
	  test "$$(python3 -I scripts/fatcheck.py $(TEST_FAT) --cat 'Kept by selftest/Привет, мир.txt')" = persisted
	@echo "test: all passed (BIOS$(if $(OVMF), + UEFI), FAT32 image checked)"

run: $(BUILD)/nekotia.iso $(DISK)
	$(QEMU) $(RUN_FLAGS) $(DISK_FLAGS) -cdrom $<

# Boots straight into the desktop (init=$(DESKTOP)); leaving it ("Exit desktop") drops to the kernel shell.
# kotatsu when its repository is cloned into user/kotatsu, else nekowm.
DESKTOP ?= $(if $(wildcard user/kotatsu/nekotia.json),kotatsu,nekowm)
$(BUILD)/nekotia-$(DESKTOP).iso: $(BUILD)/nekotia.elf $(BUILD)/limine.conf $(BUILD)/initrd.tar
	sed 's/^\( *cmdline:\).*/\1 loglevel=info init=$(DESKTOP)/' $(BUILD)/limine.conf > $(BUILD)/limine-$(DESKTOP).conf
	$(call make-iso,$(BUILD)/limine-$(DESKTOP).conf,$@,$(BUILD)/iso_$(DESKTOP))

run-desktop: $(BUILD)/nekotia-$(DESKTOP).iso $(DISK)
	$(QEMU) $(RUN_FLAGS) $(DISK_FLAGS) -cdrom $<

run-uefi: $(BUILD)/nekotia.iso $(DISK)
	@test -n "$(OVMF)" || { echo "OVMF firmware not found (install edk2-ovmf)"; exit 1; }
	$(QEMU) $(RUN_FLAGS) $(DISK_FLAGS) -bios $(OVMF) -cdrom $<

# Separate -O0 build in build/debug so breakpoints on C# lines map 1:1 to code. No sound devices (DEBUG_AUDIO=1 adds
# them): the mixer thread wakes every 10 ms and would keep showing up while stepping.
# GDB_PORT picks the loopback-only gdb server port, QEMU_EXTRA adds QEMU options (the VS Code debugger uses both).
GDB_PORT ?= 1234
QEMU_EXTRA ?=
debug: $(DISK)
	@$(MAKE) --no-print-directory BUILD=$(DEBUG_BUILD) OPT=-O0 $(DEBUG_BUILD)/nekotia.iso
	@echo "nekotia: starting QEMU paused, gdb server on 127.0.0.1:$(GDB_PORT)"
	@( sleep 1; echo "nekotia: QEMU is waiting for gdb on 127.0.0.1:$(GDB_PORT) (symbols: $(DEBUG_BUILD)/nekotia.elf)" ) &
	$(QEMU) $(if $(DEBUG_AUDIO),$(QEMU_FLAGS),$(QEMU_BASE)) $(DISK_FLAGS) $(QEMU_EXTRA) -cdrom $(DEBUG_BUILD)/nekotia.iso -gdb tcp:127.0.0.1:$(GDB_PORT) -S

# ---------------------------------------------------------------- misc

doctor:
	@scripts/doctor.sh

vscode-ext:
	@python3 -I scripts/package-vscode-extension.py
	@echo "install: code --install-extension build/vscode-nekotia-$$(sed -n 's/.*"version": "\(.*\)".*/\1/p' editor/vscode-nekotia/package.json | head -1).vsix"

clean:
	rm -rf $(BUILD)

# Only these active output trees receive our compiler's -MMD files. Never import a
# sibling configuration, a vendor build or an unrelated checkout nested under BUILD.
DEP_OUTPUT_DIRS := $(wildcard $(addprefix $(BUILD)/,kernel drivers host user))
ifneq ($(DEP_OUTPUT_DIRS),)
-include $(shell find $(DEP_OUTPUT_DIRS) -type f -name '*.d' -print)
endif
