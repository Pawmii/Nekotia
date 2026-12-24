// NVIDIA's exact ABI; all hardware access is in the checked Nekotia PCI HAL.
#include <nv.h>
#include <os-interface.h>
#include "bridge.h"
#include "pci.h"

static NV_STATUS status(enum NekoNvPciResult r)
{
    switch (r)
    {
        case NEKO_NV_PCI_OK: return NV_OK;
        case NEKO_NV_PCI_INVALID_DEVICE: return NV_ERR_INVALID_DEVICE;
        case NEKO_NV_PCI_INVALID_ARGUMENT: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_PCI_UNSUPPORTED: return NV_ERR_NOT_SUPPORTED;
        case NEKO_NV_PCI_GONE: return NV_ERR_GPU_IS_LOST;
        case NEKO_NV_PCI_IO: return NV_ERR_OPERATING_SYSTEM;
        case NEKO_NV_PCI_NOT_READY: return NV_ERR_NOT_READY;
    }
    return NV_ERR_OPERATING_SYSTEM;
}

void *NV_API_CALL os_pci_init_handle(NvU32 domain, NvU8 bus, NvU8 slot, NvU8 function,
                                       NvU16 *vendor, NvU16 *device)
{
    return neko_nv_pci_open(domain, bus, slot, function, vendor, device);
}

NV_STATUS NV_API_CALL os_pci_read_byte(void *handle, NvU32 offset, NvU8 *value)
{
    if (!value) return NV_ERR_INVALID_POINTER;
    uint32_t data;
    NV_STATUS r = status(neko_nv_pci_read(handle, offset, 1, &data));
    *value = r == NV_OK ? (NvU8)data : 0xFF;
    return r;
}

NV_STATUS NV_API_CALL os_pci_read_word(void *handle, NvU32 offset, NvU16 *value)
{
    if (!value) return NV_ERR_INVALID_POINTER;
    uint32_t data;
    NV_STATUS r = status(neko_nv_pci_read(handle, offset, 2, &data));
    *value = r == NV_OK ? (NvU16)data : 0xFFFF;
    return r;
}

NV_STATUS NV_API_CALL os_pci_read_dword(void *handle, NvU32 offset, NvU32 *value)
{
    if (!value) return NV_ERR_INVALID_POINTER;
    uint32_t data;
    NV_STATUS r = status(neko_nv_pci_read(handle, offset, 4, &data));
    *value = r == NV_OK ? data : 0xFFFFFFFF;
    return r;
}

NV_STATUS NV_API_CALL os_pci_write_byte(void *handle, NvU32 offset, NvU8 value)
{
    return status(neko_nv_pci_write(handle, offset, 1, value));
}

NV_STATUS NV_API_CALL os_pci_write_word(void *handle, NvU32 offset, NvU16 value)
{
    return status(neko_nv_pci_write(handle, offset, 2, value));
}

NV_STATUS NV_API_CALL os_pci_write_dword(void *handle, NvU32 offset, NvU32 value)
{
    return status(neko_nv_pci_write(handle, offset, 4, value));
}

// PCI hot-remove, FLR and requester atomics need device ownership and/or
// upstream bridge coordination. Report the absence of those services explicitly.
NvBool NV_API_CALL os_pci_remove_supported(void) { return NV_FALSE; }
void NV_API_CALL os_pci_remove(void *handle)
{
    (void)handle;
    neko_nv_log("[nvidia] PCI device removal is unsupported\n");
}
void NV_API_CALL os_pci_trigger_flr(void *handle)
{
    (void)handle;
    neko_nv_log("[nvidia] PCI FLR is unavailable before RM attach and state restore\n");
}
NV_STATUS NV_API_CALL os_enable_pci_req_atomics(void *handle, enum os_pci_req_atomics_type type)
{
    (void)type;
    NvU32 id;
    NV_STATUS r = os_pci_read_dword(handle, 0, &id);
    return r == NV_OK ? NV_ERR_NOT_SUPPORTED : r;
}

// Called for each enumerated PCI device by the signed module diagnostic.
// An unrelated device must be denied, not used as a synthetic NVIDIA GPU.
int neko_nv_pci_check_abi(uint32_t domain, uint8_t bus, uint8_t slot, uint8_t function,
                            uint16_t vendor, uint16_t device, uint32_t config_size, int supported)
{
    NvU16 v = 0, d = 0, w;
    NvU8 b;
    NvU32 l;
    void *h = os_pci_init_handle(domain, bus, slot, function, &v, &d);
    if (os_pci_init_handle(domain | 0x10000u, bus, slot, function, NULL, NULL) ||
        os_pci_init_handle(domain, bus, 32, function, NULL, NULL) ||
        os_pci_init_handle(domain, bus, slot, 8, NULL, NULL) ||
        os_pci_remove_supported() ||
        os_pci_read_byte(NULL, 0, &b) != NV_ERR_INVALID_DEVICE || b != 0xFF ||
        os_pci_read_word(NULL, 0, &w) != NV_ERR_INVALID_DEVICE || w != 0xFFFF ||
        os_pci_read_dword(NULL, 0, &l) != NV_ERR_INVALID_DEVICE || l != 0xFFFFFFFF ||
        os_pci_read_dword((void *)(uintptr_t)1, 0, &l) != NV_ERR_INVALID_DEVICE || l != 0xFFFFFFFF ||
        os_pci_read_dword(h, 0, NULL) != NV_ERR_INVALID_POINTER ||
        os_pci_write_byte(NULL, 4, 0) != NV_ERR_INVALID_DEVICE ||
        os_pci_write_word(NULL, 4, 0) != NV_ERR_INVALID_DEVICE ||
        os_pci_write_dword(NULL, 4, 0) != NV_ERR_INVALID_DEVICE)
        return 0;
    if (!supported)
        return !h && v == 0xFFFF && d == 0xFFFF;
    if (!h || v != vendor || d != device)
        return 0;
    return os_pci_read_byte(h, 0, &b) == NV_OK && b == (NvU8)vendor &&
           os_pci_read_byte(h, 1, &b) == NV_OK && b == (NvU8)(vendor >> 8) &&
           os_pci_read_word(h, 0, &w) == NV_OK && w == vendor &&
           os_pci_read_word(h, 2, &w) == NV_OK && w == device &&
           os_pci_read_dword(h, 0, &l) == NV_OK && l == ((NvU32)device << 16 | vendor) &&
           os_pci_read_word(h, 1, &w) == NV_ERR_INVALID_ARGUMENT && w == 0xFFFF &&
           os_pci_read_dword(h, 2, &l) == NV_ERR_INVALID_ARGUMENT && l == 0xFFFFFFFF &&
           os_pci_read_byte(h, config_size, &b) == NV_ERR_NOT_SUPPORTED && b == 0xFF &&
           os_pci_read_dword(h, 0xFFFFFFFCu, &l) == NV_ERR_NOT_SUPPORTED && l == 0xFFFFFFFF &&
           os_pci_write_word(h, 1, 0) == NV_ERR_INVALID_ARGUMENT &&
           os_pci_write_dword(h, config_size, 0) == NV_ERR_NOT_SUPPORTED &&
           os_pci_write_byte(h, 4, 4) == NV_ERR_NOT_READY &&
           os_pci_write_word(h, 4, 4) == NV_ERR_NOT_READY &&
           os_pci_write_dword(h, 4, 4) == NV_ERR_NOT_READY;
}
