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
#include "adapter_state.h"
#include "platform_os.h"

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

// Exact currently supported family/role. The pinned helper maps several
// chip families to one filename; that is not evidence our native adapter
// supports all those families. The optional GSP log image is unavailable.
static const char *firmware_path(uint32_t type, uint32_t family)
{
    if (family != NV_FIRMWARE_CHIP_FAMILY_GA10X ||
        (type != NV_FIRMWARE_TYPE_GSP && type != NV_FIRMWARE_TYPE_UCODES))
        return NULL;
    return nv_firmware_for_chip_family((nv_firmware_type_t)type,
                                       (nv_firmware_chip_family_t)family);
}

// Pinned Linux nv_get_firmware returns its separate struct firmware handle
// and only writes data/size on success. Preserve that contract. Native
// identity is the real registered supported adapter, never a probe/image
// filename or an arbitrary nv_state. This is read-only snapshot admission,
// not an authorized RM/DMA/device-start path. Current native adapter owner
// is serialized; future hotplug requires a held adapter-lifetime lease.
const void *NV_API_CALL nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type,
                                       nv_firmware_chip_family_t family,
                                       const void **data, NvU32 *size)
{
    const char *path = firmware_path(type, family);
    void *pci = NULL;
    if (!nv || !data || !size || !path || !path[0] ||
        neko_nv_adapter_pci_provenance(nv, &pci) != NEKO_NV_PCI_OK || !pci)
        return NULL;
    const void *bytes = NULL;
    uint32_t length = 0;
    const void *handle = neko_nv_firmware_snapshot_acquire(nv, pci, path, &bytes, &length);
    if (!handle) return NULL;
    // Recheck the actual read-only native identity after potentially slow
    // file I/O. Under its current serialized lifetime no raw adapter pointer
    // is dereferenced without provenance and no device is activated.
    void *live = NULL;
    if (neko_nv_adapter_pci_provenance(nv, &live) != NEKO_NV_PCI_OK ||
        live != pci || !neko_nv_firmware_snapshot_matches(handle, nv, pci, path, bytes, length)) {
        if (!neko_nv_firmware_snapshot_release(handle, 0))
            neko_nv_log("[nvidia] firmware snapshot retirement refused\n");
        return NULL;
    }
    *data = bytes;
    *size = length;
    return handle;
}

// Linux's release callback has no caller-state argument. Possession of the
// exact live handle is the kernel ownership contract; we cannot independently
// authenticate a caller device here. Never free a data pointer or a private
// no-device fixture token as a real RM snapshot.
void NV_API_CALL nv_put_firmware(const void *handle)
{
    if (handle && !neko_nv_firmware_snapshot_release(handle, 0))
        neko_nv_log("[nvidia] invalid RM firmware snapshot release\n");
}

const void *neko_nv_firmware_preflight_get(uint32_t type, uint32_t family,
                                          const void **data, uint32_t *size)
{
    const char *path = firmware_path(type, family);
    return path && path[0] ? neko_nv_firmware_snapshot_acquire(NULL, NULL, path, data, size) : NULL;
}
int neko_nv_firmware_preflight_matches(const void *handle, uint32_t type, uint32_t family,
                                       const void *data, uint32_t size)
{
    const char *path = firmware_path(type, family);
    return path && path[0] &&
           neko_nv_firmware_snapshot_matches(handle, NULL, NULL, path, data, size);
}
int neko_nv_firmware_preflight_put(const void *handle)
{
    if (!handle) return 1;
    if (neko_nv_firmware_snapshot_release(handle, 1)) return 1;
    neko_nv_log("[nvidia] invalid private firmware snapshot release\n");
    return 0;
}

static int check_unavailable_gets(void)
{
    uint32_t size = 17;
    const void *out = &size;
    // No fictitious nv_state or hardware. The vendor getter may not accept
    // NULL; the private probe may request only the supported family/types.
    return !nv_get_firmware(NULL, NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X,
                            &out, &size) && out == &size && size == 17 &&
           !neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_GSP_LOG, NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                           &out, &size) && out == &size && size == 17 &&
           !neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_AD10X,
                                           &out, &size) && out == &size && size == 17 &&
           !neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                           NULL, &size) && size == 17 &&
           !neko_nv_firmware_preflight_get(NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                           &out, NULL) && out == &size;
}

uint32_t neko_nv_verify_ga10x(void)
{
    const nv_firmware_type_t types[] = { NV_FIRMWARE_TYPE_GSP, NV_FIRMWARE_TYPE_UCODES };
    const void *handles[2] = {NULL, NULL}, *data[2] = {NULL, NULL};
    uint32_t sizes[2] = {0, 0}, verified = 0;
    const int fixture = neko_nv_integration_test();
    int ok = !fixture || (neko_nv_firmware_snapshot_idle() && check_unavailable_gets());
    // Ordinary boot verifies independently as before. The signed integration
    // fixture retains both genuine verified snapshots together, as the pinned
    // RmFetchGspRmImages does, without running that hardware-dependent owner.
    for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(types); ++i) {
        // Actual missing/altered file refusal must preserve nonzero
        // sentinels, not merely happen to write the same zero outputs.
        const void *sentinel = &sizes[i];
        data[i] = sentinel;
        sizes[i] = 17;
        handles[i] = neko_nv_firmware_preflight_get(types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                                    &data[i], &sizes[i]);
        if (!handles[i]) {
            if (data[i] != sentinel || sizes[i] != 17) ok = 0;
            data[i] = NULL;
            sizes[i] = 0;
            continue;
        }
        if (handles[i] == data[i] ||
            !neko_nv_firmware_preflight_matches(handles[i], types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                                data[i], sizes[i])) ok = 0;
        else verified |= 1u << i;
        if (fixture) {
            // These marker addresses are only compared as wrong expected
            // private registry metadata, never used as nv_state/device or
            // admitted as an actual snapshot owner. No content is logged.
            uint8_t wrong_owner = 0, wrong_pci = 0;
            const char *path = firmware_path(types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X);
            if (neko_nv_firmware_snapshot_matches(handles[i], &wrong_owner, &wrong_pci, path, data[i], sizes[i]) ||
                neko_nv_firmware_preflight_matches(handles[i], types[i ^ 1], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                                   data[i], sizes[i]) ||
                neko_nv_firmware_preflight_matches(handles[i], types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                                   data[i], sizes[i] - 1) ||
                neko_nv_firmware_preflight_matches(handles[i], types[i], NV_FIRMWARE_CHIP_FAMILY_GA10X,
                                                   &wrong_owner, sizes[i]) ||
                neko_nv_firmware_snapshot_release(data[i], 1) ||
                neko_nv_firmware_snapshot_release(handles[i], 0))
                ok = 0;
        } else {
            ok &= neko_nv_firmware_preflight_put(handles[i]);
            handles[i] = NULL;
        }
    }
    if (fixture) {
        if (handles[0] && handles[1] && (handles[0] == handles[1] || data[0] == data[1]))
            ok = 0;
        for (unsigned i = 0; i < NV_ARRAY_ELEMENTS(types); ++i) {
            if (!handles[i]) continue;
            const void *retired = handles[i];
            // Remove only this exact handle, then verify a stale replay
            // cannot consume the still-held other verified snapshot.
            if (!neko_nv_firmware_preflight_put(retired) ||
                neko_nv_firmware_snapshot_release(retired, 1)) ok = 0;
            handles[i] = NULL;
            if (handles[i ^ 1] &&
                !neko_nv_firmware_preflight_matches(handles[i ^ 1], types[i ^ 1],
                    NV_FIRMWARE_CHIP_FAMILY_GA10X, data[i ^ 1], sizes[i ^ 1])) ok = 0;
        }
        ok &= neko_nv_firmware_snapshot_idle();
        if (ok) {
            if (verified == 3)
                neko_nv_log("[nvidia] actual verified GSP and UCODES snapshot pair independent opaque handles and retirement verified\n");
            else if (verified)
                neko_nv_log("[nvidia] actual partial firmware snapshot independent opaque handle and missing resource refusal verified\n");
            else
                neko_nv_log("[nvidia] actual absent/invalid firmware snapshot refusal and unchanged outputs verified\n");
        }
    }
    // Existing 0..3 mask semantics on valid paths. An invariant failure
    // must never masquerade as an absent file or a verified firmware pair.
    if (!ok) {
        neko_nv_log("[nvidia] firmware snapshot ownership invariant failed\n");
        return 0x80000000u;
    }
    return verified;
}
