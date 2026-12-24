// Only fixed-width values cross the boundary between NVIDIA's C and Nekotia's C++.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct NvChip {
    uint32_t id;
    const char *gsp;
    const char *ucodes;
};

#define NEKO_NV_VERSION_IOCTL 0xc04846d2u
struct NvVersion {
    uint32_t command, reply;
    char version[64];
};

int neko_nv_match(uint8_t cls, uint8_t sub, uint16_t vendor, uint16_t device,
                  uint16_t sub_vendor, uint16_t sub_device);
uint32_t neko_nv_boot_offset(void);
int neko_nv_chip(uint32_t boot42, struct NvChip *chip);
const char *neko_nv_version(void);
int neko_nv_version_check(struct NvVersion *version);

uint32_t neko_nv_verify_ga10x(void);
const void *neko_nv_read_firmware(const char *path, uint32_t *size);
void neko_nv_free_firmware(const void *data);
uint32_t neko_nv_pid(void);
void neko_nv_process_name(char *dest, uint32_t size);
void neko_nv_log(const char *message);
void neko_nv_log_number(uint32_t value);

#ifdef __cplusplus
}
#endif
