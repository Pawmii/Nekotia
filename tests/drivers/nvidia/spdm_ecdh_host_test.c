// Isolated host-only P384 backend interoperability/lifetime test.
// Success entropy is exclusively Linux getrandom, never a deterministic
// fixture, device data, or a fallback linked into the Nekotia module.
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include "rng_os.h"
#include "spdm_x509_os.h"

// Exact pinned cryptlib_ec.h ABI and SECP384R1 NID. No private-key interface.
#define P384_NID 0x0205u
extern void *libspdm_ec_new_by_nid(size_t nid);
extern void libspdm_ec_free(void *ctx);
extern bool libspdm_ec_generate_key(void *ctx, uint8_t *pub, size_t *size);
extern bool libspdm_ec_compute_key(void *ctx, const uint8_t *peer, size_t peer_size,
                                  uint8_t *shared, size_t *shared_size);
static unsigned outstanding, allocation_calls, allocation_fail_at, rng_calls, rng_fail_at;
static bool available = true;
void *neko_nv_alloc(uint64_t size)
{
    if (++allocation_calls == allocation_fail_at) return NULL;
    void *p = malloc((size_t)size);
    if (p) ++outstanding;
    return p;
}
void neko_nv_free(void *p)
{
    if (!p) return;
    if (!outstanding) abort();
    --outstanding;
    free(p);
}
static void wipe(void *p, size_t n)
{
    volatile uint8_t *bytes = p;
    while (n--) *bytes++ = 0;
}
static bool fill(uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}
enum NekoNvRngResult neko_nv_rng_status(void)
{ return available ? NEKO_NV_RNG_OK : NEKO_NV_RNG_UNVERIFIED; }
bool libspdm_random_bytes(uint8_t *p, size_t n)
{
    ++rng_calls;
    if (!available || !p || !n) return false;
    if (rng_calls == rng_fail_at) {
        // Deliberately fail an official backend request after a partial
        // host CSPRNG fill. The adapter must discard/zeroize that request
        // and its partial key; there is no alternate successful source.
        if (n > 1) (void)fill(p, n / 2);
        return false;
    }
    if (fill(p, n)) return true;
    wipe(p, n);
    return false;
}
static bool is_set(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; ++i) if (p[i] != v) return false;
    return true;
}
static bool partial_rng_failure(void)
{
    bool ok = false;
    void *a = libspdm_ec_new_by_nid(P384_NID), *b = libspdm_ec_new_by_nid(P384_NID);
    uint8_t ap[96], bp[96], secret[48];
    memset(ap, 0xA5, sizeof(ap)); memset(bp, 0x5A, sizeof(bp)); memset(secret, 0xA5, sizeof(secret));
    if (!a || !b) goto out;
    // Allow one actual fresh random request, then withhold a subsequent
    // one. No ephemeral key or shared result may be published on failure.
    rng_calls = 0; rng_fail_at = 2;
    size_t size = sizeof(ap), secret_size = sizeof(secret);
    if (libspdm_ec_generate_key(a, ap, &size) || rng_calls < rng_fail_at || size != sizeof(ap) ||
        !is_set(ap, sizeof(ap), 0xA5) || libspdm_ec_compute_key(a, bp, sizeof(bp), secret, &secret_size) ||
        !is_set(secret, sizeof(secret), 0xA5)) goto out;
    rng_fail_at = 0;
    if (!libspdm_ec_generate_key(a, ap, &size) || size != sizeof(ap)) goto out;
    size = sizeof(bp);
    if (!libspdm_ec_generate_key(b, bp, &size) || size != sizeof(bp)) goto out;
    // The derive itself also requires native entropy for side-channel
    // countermeasures and must consume/erase the failed context.
    rng_calls = 0; rng_fail_at = 1;
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), secret, &secret_size) || !rng_calls ||
        secret_size != sizeof(secret) || !is_set(secret, sizeof(secret), 0xA5)) goto out;
    rng_fail_at = 0;
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), secret, &secret_size) || !is_set(secret, sizeof(secret), 0xA5)) goto out;
    ok = true;
out:
    rng_fail_at = 0;
    libspdm_ec_free(a); libspdm_ec_free(b);
    wipe(ap, sizeof(ap)); wipe(bp, sizeof(bp)); wipe(secret, sizeof(secret));
    return ok;
}
int main(void)
{
    if (neko_nv_spdm_ecdh_check() != 2 || outstanding) return 1;
    available = false;
    if (neko_nv_spdm_ecdh_check() != 1 || outstanding) return 1;
    available = true;
    if (!partial_rng_failure() || outstanding) return 1;
    // Exhaust context creation boundaries, then representative early
    // actual generate/derive allocation failures (no fixture success).
    allocation_calls = allocation_fail_at = 0;
    void *key = libspdm_ec_new_by_nid(P384_NID);
    if (!key) return 1;
    libspdm_ec_free(key);
    if (outstanding) return 1;
    unsigned total = allocation_calls;
    for (allocation_fail_at = 1; allocation_fail_at <= total; ++allocation_fail_at) {
        allocation_calls = 0;
        key = libspdm_ec_new_by_nid(P384_NID);
        if (key) { libspdm_ec_free(key); return 1; }
        if (outstanding) return 1;
    }
    allocation_fail_at = 0;
    allocation_calls = 0;
    if (neko_nv_spdm_ecdh_check() != 2 || outstanding) return 1;
    unsigned budget = allocation_calls, samples = 0;
    for (unsigned i = 1; i <= budget; ++i) {
        if (i > 16 && (uint64_t)i * 96 / budget == (uint64_t)(i - 1) * 96 / budget) continue;
        allocation_calls = 0;
        allocation_fail_at = i;
        int result = neko_nv_spdm_ecdh_check();
        // Some official arithmetic allocation lengths can vary with actual
        // fresh entropy; only count faults that were genuinely reached.
        if (outstanding || (allocation_calls >= i && result != 0)) {
            fprintf(stderr, "ECDHE allocation failure %u failed (live=%u)\n", i, outstanding);
            return 1;
        }
        if (allocation_calls >= i) ++samples;
    }
    allocation_fail_at = 0;
    if (!samples || neko_nv_spdm_ecdh_check() != 2 || outstanding) return 1;
    printf("P384 ECDHE host CSPRNG pair, source denial, partial generation/derive refusal, %u create and %u sampled allocation faults passed (no device trust)\n",
           total, samples);
    return 0;
}
