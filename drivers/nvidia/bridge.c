// Compile original vendor units exactly once. The generated native osapi
// output exposes only its existing private version checker; the public RM
// wrapper needs full RM thread-state machinery, which isn't initialized yet.
#include <nvUnixVersion.h>
#define NV_FIRMWARE_FOR_NAME(name) "/lib/firmware/nvidia/" NV_VERSION_STRING "/" name ".bin"
#include <nv_ref.h>
#include <nv.h>
#include <nv_escape.h>
#include <nv-ioctl.h>
#include <os-interface.h>
#include "gpu/gpu.h"
#include "gpu_mgr/gpu_mgr.h"
#include "g_hal.h"
#include <nv-firmware-chip-family-select.h>
#include <nv-firmware.h>
#include "bridge.h"

extern NV_STATUS RmPerformVersionCheck(void *data, NvU32 size);

// The vendor's actual table is defined in hal_mgr.c by g_hal_archimpl.h.
// Its declared FLAT layout and dimension match the pinned generated code;
// do not instantiate a second copy by including the defining header.
extern const struct ChipID {
    NvU32 arch, impl, hidrev;
} chipID[HAL_IMPL_MAXIMUM];

int neko_nv_match(uint8_t cls, uint8_t sub, uint16_t vendor, uint16_t device,
                  uint16_t sub_vendor, uint16_t sub_device)
{
    return rm_is_supported_pci_device(cls, sub, vendor, device, sub_vendor, sub_device, NV_FALSE);
}

uint32_t neko_nv_boot_offset(void)
{
    return NV_PMC_BOOT_42;
}

int neko_nv_chip(uint32_t boot42, struct NvChip *chip)
{
    if (!gpumgrIsDeviceRmFirmwareCapable(boot42, NV_FALSE, NV_FALSE, NULL, NULL))
        return 0;
    NvU32 arch = decodePmcBoot42Architecture(boot42);
    NvU32 impl = DRF_VAL(_PMC, _BOOT_42, _IMPLEMENTATION, boot42);
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(chipID); ++i)
    {
        if (chipID[i].arch != arch || chipID[i].impl != impl || chipID[i].hidrev)
            continue;
        nv_firmware_chip_family_t family = nv_firmware_get_chip_family(arch << GPU_ARCH_SHIFT, impl);
        chip->id = decodePmcBoot42ChipId(boot42);
        chip->gsp = nv_firmware_for_chip_family(NV_FIRMWARE_TYPE_GSP, family);
        chip->ucodes = nv_firmware_for_chip_family(NV_FIRMWARE_TYPE_UCODES, family);
        return chip->gsp[0] && chip->ucodes[0];
    }
    return 0;
}

const char *neko_nv_version(void)
{
    return NV_VERSION_STRING;
}

int neko_nv_version_check(struct NvVersion *version)
{
    _Static_assert(sizeof(*version) == sizeof(nv_ioctl_rm_api_version_t), "version ABI");
    _Static_assert(NEKO_NV_VERSION_IOCTL == (0xc0000000u | (sizeof(*version) << 16) |
                   (NV_IOCTL_MAGIC << 8) | NV_ESC_CHECK_VERSION_STR), "Linux ioctl encoding");
    nv_ioctl_rm_api_version_t params;
    __builtin_memcpy(&params, version, sizeof(params));
    NV_STATUS status = RmPerformVersionCheck(&params, sizeof(params));
    __builtin_memcpy(version, &params, sizeof(params));
    return status == NV_OK;
}

NvBool NV_API_CALL os_is_vgx_hyper(void)
{
    return NV_FALSE; // Nekotia is not an NVIDIA vGPU host.
}

char *NV_API_CALL os_string_copy(char *dst, const char *src)
{
    char *p = dst;
    while ((*p++ = *src++)) {}
    return dst;
}

NvU32 NV_API_CALL os_get_current_process(void)
{
    return neko_nv_pid();
}

void NV_API_CALL os_get_current_process_name(char *dst, NvU32 size)
{
    neko_nv_process_name(dst, size);
}

// RM owns the returned handle until nv_put_firmware. The data is the same
// private snapshot whose digest was checked by the Nekotia VFS adapter.
const void *NV_API_CALL nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type,
                                       nv_firmware_chip_family_t family,
                                       const void **data, NvU32 *size)
{
    (void)nv;
    *size = 0;
    *data = neko_nv_read_firmware(nv_firmware_for_chip_family(type, family), size);
    return *data;
}

void NV_API_CALL nv_put_firmware(const void *handle)
{
    if (handle)
        neko_nv_free_firmware(handle);
}

uint32_t neko_nv_verify_ga10x(void)
{
    const nv_firmware_type_t types[] = { NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_TYPE_UCODES };
    uint32_t verified = 0;
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(types); ++i)
    {
        const void *data;
        NvU32 size;
        const void *handle = nv_get_firmware(NULL, types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                             &data, &size);
        if (handle && data && size)
            verified |= 1u << i;
        nv_put_firmware(handle);
    }
    return verified;
}
