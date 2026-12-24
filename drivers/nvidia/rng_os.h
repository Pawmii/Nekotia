#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A bounded native random-byte source. OK means this request obtained all
// bytes from carry-valid CPU DRNG outputs under the current source policy,
// never a claim of FIPS certification or proof of physical host provenance.
enum NekoNvRngResult {
    NEKO_NV_RNG_OK,
    NEKO_NV_RNG_INVALID,
    NEKO_NV_RNG_UNSUPPORTED,
    NEKO_NV_RNG_UNVERIFIED,
    NEKO_NV_RNG_NOT_READY,
    NEKO_NV_RNG_HEALTH_FAILURE
};
enum NekoNvRngResult neko_nv_rng_status(void);
enum NekoNvRngResult neko_nv_rng_fill(void *output, uint64_t size);
int neko_nv_rng_private_check(void);
// 1: actual native callbacks succeeded; 0: verified unavailable/fail-closed;
// -1: broken diagnostic or invalid callback behavior. No entropy bytes logged.
int neko_nv_rng_check(void);

#ifdef __cplusplus
}
#endif
