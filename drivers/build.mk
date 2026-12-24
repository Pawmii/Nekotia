# A persistent local signing identity. Deleting build/ never rotates the trust root.
DRIVER_KEYS ?= $(HOME)/.config/nekotia/drivers
DRIVER_PRIVATE := $(DRIVER_KEYS)/signing.pem
DRIVER_PUBLIC := $(DRIVER_KEYS)/public.pem
MOD := $(BUILD)/drivers
DRIVER_TOOL := python3 -I scripts/build-driver.py
DRIVER_NAMES := $(shell sed -n 's/^DRIVER(\([a-z_]*\))$$/\1/p' drivers/catalog.def)
include drivers/nvidia/build.mk
DRIVER_FILES := $(addprefix $(MOD)/,$(addsuffix .drv,$(DRIVER_NAMES)))
DRIVER_PRELINKS := $(DRIVER_FILES:.drv=.prelink)
DRIVER_DEPS := drivers/catalog.def drivers/module.ld scripts/build-driver.py drivers/build.mk drivers/nvidia/build.mk
MONO := runtime/third_party/monocypher/src
KERNEL_OBJS += $(MOD)/monocypher.o $(MOD)/monocypher-ed25519.o
KERNEL_LDFLAGS += -T $(MOD)/platform.ld

.PHONY: drivers
drivers: $(DRIVER_FILES)

$(DRIVER_PRIVATE) $(DRIVER_PUBLIC) &:
	@umask 077; mkdir -p $(DRIVER_KEYS) $(BUILD)/tools
	@test ! -e $(DRIVER_PRIVATE) && test ! -e $(DRIVER_PUBLIC) || { echo "Incomplete signing identity in $(DRIVER_KEYS); restore the missing file"; exit 1; }
	$(CC) scripts/driver-keygen.c -lcrypto -o $(BUILD)/tools/driver-keygen
	$(BUILD)/tools/driver-keygen $(DRIVER_PRIVATE) $(DRIVER_PUBLIC)

$(MOD)/public.hpp: $(DRIVER_PUBLIC) scripts/build-driver.py
	@mkdir -p $(@D)
	$(DRIVER_TOOL) public $< $@

$(BUILD)/kernel/runtime/src/arch/x86_64/drivers.cpp.o: $(MOD)/public.hpp $(MOD)/layout.inc $(MOD)/catalog.inc
$(BUILD)/kernel/runtime/src/arch/x86_64/drivers.cpp.o: private KERNEL_FLAGS += -I$(MOD) -I$(MONO) -Idrivers

$(MOD)/monocypher.o: $(MONO)/monocypher.c
$(MOD)/monocypher-ed25519.o: $(MONO)/optional/monocypher-ed25519.c
$(MOD)/monocypher.o $(MOD)/monocypher-ed25519.o:
	@mkdir -p $(@D)
	clang $(filter-out -std=c++20 -fno-rtti -fno-threadsafe-statics -Wno-deprecated-volatile,$(KERNEL_FLAGS)) -std=c99 -ffunction-sections -fdata-sections -I$(MONO) -c $< -o $@

$(MOD)/platform.gen.o: $(GEN_CPP)
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -DNEKO_PLATFORM_MODULE -c $< -o $@

$(MOD)/%.o: drivers/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/%.hw.o: runtime/src/drivers/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -c $< -o $@

$(MOD)/%.pci.o: drivers/pci.cpp
	@mkdir -p $(@D)
	$(CXX) $(KERNEL_FLAGS) -DDRV_$* -DDRIVER_PROBE=probe_$* -c $< -o $@

PLATFORM_OBJS := $(MOD)/platform.o $(MOD)/platform.gen.o
$(MOD)/platform.ld: $(MOD)/platform.prelink $(DRIVER_DEPS)
	$(DRIVER_TOOL) prepare $< $@

$(MOD)/catalog.inc: $(DRIVER_DEPS)
	@mkdir -p $(@D)
	printf 'DRIVER(%s)\n' $(DRIVER_NAMES) > $@

$(MOD)/layout.inc: $(MOD)/catalog.inc $(DRIVER_PRELINKS) $(DRIVER_DEPS)
	$(DRIVER_TOOL) layout $@ $(DRIVER_PRELINKS)

$(MOD)/kernel.ld: $(BUILD)/nekotia.elf $(DRIVER_DEPS)
	$(DRIVER_TOOL) imports $< $@

$(MOD)/platform.prelink $(MOD)/platform.drv: $(PLATFORM_OBJS)
$(MOD)/stopwatch.prelink $(MOD)/stopwatch.drv: $(MOD)/stopwatch.o
PCI_NAMES := $(filter-out platform stopwatch nvidia,$(DRIVER_NAMES))
PCI_MODULES := $(addprefix $(MOD)/,$(PCI_NAMES))
$(addsuffix .prelink,$(PCI_MODULES)): $(MOD)/%.prelink: $(MOD)/%.pci.o $(MOD)/%.hw.o
$(addsuffix .drv,$(PCI_MODULES)): $(MOD)/%.drv: $(MOD)/%.pci.o $(MOD)/%.hw.o
$(filter $(MOD)/virtio_%,$(DRIVER_PRELINKS) $(DRIVER_FILES)): $(MOD)/virtio.hw.o

$(DRIVER_PRELINKS): $(DRIVER_DEPS)
	$(DRIVER_TOOL) prelink $(LD) $@ $(filter %.o,$^)

$(DRIVER_FILES): $(MOD)/layout.inc $(MOD)/kernel.ld $(DRIVER_PRIVATE) $(DRIVER_PUBLIC) $(DRIVER_DEPS)
	$(DRIVER_TOOL) build $(LD) $@ $(BUILD)/nekotia.stage1.elf $(DRIVER_PRIVATE) $(DRIVER_PUBLIC) $(filter %.o,$^)
