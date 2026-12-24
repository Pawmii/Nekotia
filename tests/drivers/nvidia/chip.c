// Run the exact RM object linked into the signed image with synthetic PCI and BAR0 values.
#include "bridge.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

uint32_t neko_nv_pid(void) { return 0; }
void neko_nv_process_name(char *dest, uint32_t size) { if (size) *dest = 0; }
void neko_nv_log(const char *message) { fputs(message, stderr); }

const void *neko_nv_read_firmware(const char *path, uint32_t *size) {
    *size = 0;
    return NULL;
}
void neko_nv_free_firmware(const void *ptr) { assert(0 && "no firmware on host test"); }

int main(void) {
    assert(!neko_nv_verify_ga10x());
    assert(neko_nv_match(3, 0, 0x10de, 0x2504, 0, 0));
    assert(neko_nv_match(3, 2, 0x10de, 0x2504, 0, 0));
    assert(!neko_nv_match(4, 3, 0x10de, 0x228e, 0, 0));
    assert(!neko_nv_match(3, 0, 0x1234, 0x1111, 0, 0));
    assert(neko_nv_boot_offset() == 0xa00);
    struct NvChip chip = {0};
    assert(neko_nv_chip(0x17600000, &chip) && chip.id == 0x176);
    assert(!strcmp(chip.gsp, "/lib/firmware/nvidia/620.73.04/gsp_ga10x.bin"));
    assert(!strcmp(chip.ucodes, "/lib/firmware/nvidia/620.73.04/ucodes_ga10x.bin"));
    assert(neko_nv_chip(0x16600000, &chip) && chip.id == 0x166);
    assert(!strcmp(chip.gsp, "/lib/firmware/nvidia/620.73.04/gsp_tu10x.bin"));
    assert(!neko_nv_chip(0x13600000, &chip)); // Pascal
    assert(!neko_nv_chip(0x17f00000, &chip)); // unknown implementation
    assert(!neko_nv_chip(0xffffffff, &chip)); // unreachable
    assert(!neko_nv_chip(0, &chip));
    puts("NVIDIA RM: PCI, BOOT42 and firmware selection passed");
}
