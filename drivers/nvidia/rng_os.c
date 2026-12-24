// Exact pinned NVIDIA OS and SPDM random byte interfaces. Do not call
// Linux syscall random_bytes(): its optional timing fallback is not an
// authorized source for firmware authentication.
#include <nv.h>
#include <os-interface.h>
#include <stddef.h>
#include <stdbool.h>
#include "bridge.h"
#include "rng_os.h"

NV_STATUS NV_API_CALL os_get_random_bytes(NvU8 *bytes, NvU16 count)
{
    switch (neko_nv_rng_fill(bytes, count))
    {
        case NEKO_NV_RNG_OK: return NV_OK;
        case NEKO_NV_RNG_INVALID: return NV_ERR_INVALID_ARGUMENT;
        case NEKO_NV_RNG_UNSUPPORTED: return NV_ERR_NOT_SUPPORTED;
        case NEKO_NV_RNG_UNVERIFIED:
        case NEKO_NV_RNG_NOT_READY:
        case NEKO_NV_RNG_HEALTH_FAILURE: return NV_ERR_NOT_READY;
    }
    return NV_ERR_NOT_READY;
}

bool libspdm_random_bytes(uint8_t *output, size_t size)
{
    return neko_nv_rng_fill(output, size) == NEKO_NV_RNG_OK;
}

static void erase(void *p, size_t size)
{
    volatile uint8_t *bytes = p;
    while (size--) *bytes++ = 0;
}

static bool cleared(const uint8_t *p, size_t size)
{
    uint8_t any = 0;
    while (size--) any |= *p++;
    return any == 0;
}

static const char *reason(enum NekoNvRngResult state)
{
    switch (state) {
        case NEKO_NV_RNG_OK: return "native CPU source eligible, generation failed";
        case NEKO_NV_RNG_UNSUPPORTED: return "RDRAND instruction unavailable";
        case NEKO_NV_RNG_UNVERIFIED: return "guest, confidential/unknown platform, or test boot";
        case NEKO_NV_RNG_HEALTH_FAILURE: return "repeat guard refused source";
        case NEKO_NV_RNG_NOT_READY: return "bounded instruction retries exhausted";
        default: return "invalid output argument";
    }
}

int neko_nv_rng_check(void)
{
    if (!neko_nv_rng_private_check() ||
        os_get_random_bytes(NULL, 1) != NV_ERR_INVALID_ARGUMENT ||
        libspdm_random_bytes(NULL, 1))
        return -1;

    // Exercise the actual ABI callbacks on private buffers. Positive output
    // is never printed, compared to a fixed seed, persisted, or exported.
    uint8_t rm[13], spdm[19];
    __builtin_memset(rm, 0xA5, sizeof(rm));
    __builtin_memset(spdm, 0x5A, sizeof(spdm));
    if (libspdm_random_bytes(rm, (size_t)-1) || rm[0] != 0xA5)
    {
        erase(rm, sizeof(rm));
        erase(spdm, sizeof(spdm));
        return -1;
    }
    enum NekoNvRngResult initial = neko_nv_rng_status();
    NV_STATUS first = os_get_random_bytes(rm, sizeof(rm));
    bool second = libspdm_random_bytes(spdm, sizeof(spdm));
    bool rm_ok = first == NV_OK;
    bool correct = (rm_ok || cleared(rm, sizeof(rm))) &&
                   (second || cleared(spdm, sizeof(spdm))) &&
                   (initial == NEKO_NV_RNG_OK || (!rm_ok && !second)) &&
                   (rm_ok || first == NV_ERR_NOT_READY || first == NV_ERR_NOT_SUPPORTED);
    erase(rm, sizeof(rm));
    erase(spdm, sizeof(spdm));
    if (!correct) return -1;
    if (rm_ok && second)
    {
        neko_nv_log("[nvidia] native CPU random-byte callbacks succeeded (current source policy; not hardware certification)\n");
        return 1;
    }
    enum NekoNvRngResult final = neko_nv_rng_status();
    neko_nv_log("[nvidia] authenticated entropy unavailable: ");
    neko_nv_log(reason(final));
    neko_nv_log("; failed requests erased, no fallback\n");
    return 0;
}
