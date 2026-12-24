# Exercise a signed image larger than the former 2 MiB slot, in the middle of the catalog.
# Run with make -f tests/drivers/large.mk test
BUILD := build/large-driver
include Makefile

$(MOD)/bochs.prelink $(MOD)/bochs.drv: $(MOD)/large.o
$(MOD)/large.o: tests/drivers/large.S
	@mkdir -p $(@D)
	$(CXX) --target=x86_64-unknown-none-elf -c $< -o $@

.PHONY: check-large-image
test: check-large-image
check-large-image: $(MOD)/bochs.drv
	@test "$$(wc -c < $<)" -gt 16777216
