// Actual pinned OS copy-table contract used by chipset_pcie.c. It offers
// only the verified, immutable, compatible native MCFG table, never a
// physical address or generic firmware mapping. All callers are kernel RM.
#include "core/core.h"
#include "os/os.h"
#include "mcfg_os.h"
#include "bridge.h"

#define MCFG_SIGNATURE NvU32_BUILD('G','F','C','M')

static NV_STATUS state_status(NvU32 state)
{
    switch (state)
    {
        case NEKO_NV_MCFG_READY: return NV_OK;
        case NEKO_NV_MCFG_INVALID: return NV_ERR_INVALID_DATA;
        case NEKO_NV_MCFG_UNKNOWN:
        case NEKO_NV_MCFG_ABSENT:
        case NEKO_NV_MCFG_UNSUPPORTED_LAYOUT: return NV_ERR_NOT_SUPPORTED;
    }
    return NV_ERR_INVALID_STATE;
}

uint32_t neko_nv_mcfg_os_init(void)
{
    // The portable caller treats this as availability of actual table
    // bytes, not general ACPI support. Pinned GetMcfgTableFromOS can
    // return TRUE after successful init even if its size query is empty
    // or unexpectedly successful. The immutable native service only
    // advertises init when the exact nonempty query/copy contract holds.
    // The portable helper itself is unchanged and has not been executed.
    return state_status(neko_nv_mcfg_native_state());
}

uint32_t neko_nv_mcfg_os_get(uint32_t signature, void **table, uint32_t capacity,
                            uint32_t *required)
{
    if (!required) return NV_ERR_INVALID_ARGUMENT;
    if (signature != MCFG_SIGNATURE) return NV_ERR_NOT_SUPPORTED;
    NV_STATUS status = state_status(neko_nv_mcfg_native_state());
    if (status != NV_OK) return status;

    // Pinned GetMcfgTableFromOS first calls with NULL and zero capacity,
    // requiring non-OK with a nonzero exact size, then allocates its own
    // buffer and calls with its address in *table. Preserve the pointer.
    if (!table)
    {
        if (capacity) return NV_ERR_INVALID_ARGUMENT;
        *required = NEKO_NV_MCFG_BYTES;
        return NV_ERR_BUFFER_TOO_SMALL;
    }
    if (!*table) return NV_ERR_INVALID_ARGUMENT;
    if (capacity < NEKO_NV_MCFG_BYTES)
    {
        *required = NEKO_NV_MCFG_BYTES;
        return NV_ERR_BUFFER_TOO_SMALL;
    }

    uint8_t local[NEKO_NV_MCFG_BYTES];
    if (!neko_nv_mcfg_native_copy(local, sizeof(local))) return NV_ERR_INVALID_STATE;
    // The trusted vendor caller owns the already allocated kernel buffer.
    // Copy only the exact bounded table, not capacity bytes, no new map.
    portMemCopy(*table, NEKO_NV_MCFG_BYTES, local, NEKO_NV_MCFG_BYTES);
    *required = NEKO_NV_MCFG_BYTES;
    return NV_OK;
}

static int filled(const uint8_t *bytes, uint32_t n, uint8_t v)
{
    for (uint32_t i = 0; i < n; ++i) if (bytes[i] != v) return 0;
    return 1;
}

int neko_nv_mcfg_check(void)
{
    // Actual vendor entry points, not optimizer-folded calls to a stand-in.
    __typeof__(&osInitGetAcpiTable) volatile init = osInitGetAcpiTable;
    __typeof__(&osGetAcpiTable) volatile get = osGetAcpiTable;
    if (!neko_nv_mcfg_native_check()) return -1;

    uint8_t actual[NEKO_NV_MCFG_BYTES + 4], expected[NEKO_NV_MCFG_BYTES];
    portMemSet(actual, 0xa5, sizeof(actual));
    portMemSet(expected, 0x5a, sizeof(expected));
    void *target = actual, *null_buffer = NULL;
    NvU32 required = 0x11223344u;
    const NvU32 state = neko_nv_mcfg_native_state();
    NV_STATUS status = state_status(state);
    if (init() != status ||
        get(MCFG_SIGNATURE ^ 1u, &target, sizeof(actual), &required) != NV_ERR_NOT_SUPPORTED ||
        get(MCFG_SIGNATURE, &target, sizeof(actual), NULL) != NV_ERR_INVALID_ARGUMENT ||
        required != 0x11223344u || target != actual || !filled(actual, sizeof(actual), 0xa5))
        return -1;

    if (state != NEKO_NV_MCFG_READY)
    {
        if (state > NEKO_NV_MCFG_READY || status == NV_OK ||
            get(MCFG_SIGNATURE, NULL, 0, &required) != status ||
            get(MCFG_SIGNATURE, &target, sizeof(actual), &required) != status ||
            required != 0x11223344u || target != actual ||
            !filled(actual, sizeof(actual), 0xa5) ||
            neko_nv_mcfg_native_copy(expected, sizeof(expected)) ||
            !filled(expected, sizeof(expected), 0x5a))
            return -1;
        neko_nv_log("[nvidia] vendor-compatible MCFG table copy unavailable; no raw firmware map or grant\n");
        return 0;
    }

    if (get(MCFG_SIGNATURE, NULL, 1, &required) != NV_ERR_INVALID_ARGUMENT ||
        get(MCFG_SIGNATURE, &null_buffer, sizeof(actual), &required) != NV_ERR_INVALID_ARGUMENT ||
        null_buffer || required != 0x11223344u ||
        get(MCFG_SIGNATURE, NULL, 0, &required) != NV_ERR_BUFFER_TOO_SMALL ||
        required != NEKO_NV_MCFG_BYTES ||
        get(MCFG_SIGNATURE, &target, NEKO_NV_MCFG_BYTES - 1, &required) != NV_ERR_BUFFER_TOO_SMALL ||
        required != NEKO_NV_MCFG_BYTES || target != actual || !filled(actual, sizeof(actual), 0xa5) ||
        !neko_nv_mcfg_native_copy(expected, sizeof(expected)) ||
        get(MCFG_SIGNATURE, &target, sizeof(actual), &required) != NV_OK ||
        required != NEKO_NV_MCFG_BYTES || target != actual ||
        portMemCmp(actual, expected, sizeof(expected)) ||
        !filled(actual + NEKO_NV_MCFG_BYTES, sizeof(actual) - NEKO_NV_MCFG_BYTES, 0xa5))
        return -1;

    // Mutating the caller's private buffer cannot mutate the boot snapshot.
    actual[0] ^= 1;
    if (get(MCFG_SIGNATURE, &target, NEKO_NV_MCFG_BYTES, &required) != NV_OK ||
        target != actual || required != NEKO_NV_MCFG_BYTES ||
        portMemCmp(actual, expected, sizeof(expected)) ||
        !filled(actual + NEKO_NV_MCFG_BYTES, sizeof(actual) - NEKO_NV_MCFG_BYTES, 0xa5) ||
        neko_nv_mcfg_native_state() != NEKO_NV_MCFG_READY)
        return -1;
    neko_nv_log("[nvidia] actual immutable native MCFG size/copy contract verified; no config access or DMA grant\n");
    return 1;
}
