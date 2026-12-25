// Only fixed-width values cross the boundary between NVIDIA's C and Nekotia's C++.
#pragma once
#include <stdint.h>
#include "adapter_lifetime.h"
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
// Kernel-private snapshot backend. The opaque nonrecycled handle, not its
// data pointer, owns verified bytes and one actual adapter lifetime ticket.
// The preflight has NULL lease/owner/pci. For a real acquisition the caller
// holds the exact lease throughout I/O; success moves it into the snapshot
// and clears the caller's receipt. Failure leaves lease and outputs intact.
const void *neko_nv_firmware_snapshot_acquire(NekoNvAdapterRef *lease, const void *owner,
    const void *pci, const char *path, const void **data, uint32_t *size);
int neko_nv_firmware_snapshot_matches(const void *handle, const void *owner,
    const void *pci, const char *path, const void *data, uint32_t size);
// The pinned release ABI has no caller-owner parameter: possession of the
// exact handle is authority. Keep preflight and actual RM handle roles
// distinct; reject wrong role, arbitrary data pointers and retired tokens.
int neko_nv_firmware_snapshot_release(const void *handle, int preflight);
// Private serialized loader fixture checks no published/loading/retiring
// snapshot owner remains (not a general live-device readiness claim).
int neko_nv_firmware_snapshot_idle(void);
// Existing trusted NULL-device probes/stages use these PRIVATE helpers,
// never nv_get_firmware(NULL,...). No device/client or DMA grant.
const void *neko_nv_firmware_preflight_get(uint32_t type, uint32_t family,
    const void **data, uint32_t *size);
int neko_nv_firmware_preflight_matches(const void *handle, uint32_t type,
    uint32_t family, const void *data, uint32_t size);
int neko_nv_firmware_preflight_put(const void *handle);
uint32_t neko_nv_pid(void);
void neko_nv_process_name(char *dest, uint32_t size);
void neko_nv_log(const char *message);
void neko_nv_log_number(uint32_t value);

#ifdef __cplusplus
}
#endif
