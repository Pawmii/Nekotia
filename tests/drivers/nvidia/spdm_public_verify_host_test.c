// Host-only existing public verification vectors and allocator fault paths.
// No key generation, signing or certificate trust validation in this test.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "spdm_x509_os.h"
#include "spdm_x509_public_test.h"
#include "spdm_public_verify_test.h"

// Exact public extraction/free ABI from pinned libspdm library/cryptlib.h.
// Standalone host harness has no dependency on vendor/native build headers.
extern bool libspdm_ec_get_public_key_from_x509(const uint8_t *, size_t, void **);
extern void libspdm_ec_free(void *);
extern bool libspdm_rsa_get_public_key_from_x509(const uint8_t *, size_t, void **);
extern void libspdm_rsa_free(void *);

static unsigned outstanding, calls, fail_at;
void *neko_nv_alloc(uint64_t size)
{
    if (++calls == fail_at) return NULL;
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
// Exhaust the actual independent extraction/allocation/ownership paths,
// checking that failure never changes even a non-NULL output sentinel.
typedef bool (*extract_fn)(const uint8_t *, size_t, void **);
typedef void (*free_fn)(void *);
static unsigned extraction_faults(extract_fn extract, free_fn destroy,
                                  const uint8_t *cert, size_t size)
{
    unsigned sentinel = 0;
    void *out = &sentinel;
    calls = fail_at = 0;
    if (!extract(cert, size, &out) || !out || out == &sentinel) return 0;
    destroy(out);
    if (outstanding) return 0;
    unsigned total = calls;
    for (fail_at = 1; fail_at <= total; ++fail_at) {
        calls = 0;
        out = &sentinel;
        bool success = extract(cert, size, &out);
        if (success && out && out != &sentinel) destroy(out);
        if (success || outstanding || out != &sentinel) {
            fprintf(stderr, "Public extraction allocation failure path %u failed (live=%u)\n", fail_at, outstanding);
            return 0;
        }
    }
    fail_at = 0;
    return total;
}
int main(void)
{
    if (!neko_nv_spdm_public_verify_check() || outstanding) {
        fputs("Public signature verification or lifecycle failed\n", stderr);
        return 1;
    }
    unsigned ec = extraction_faults(libspdm_ec_get_public_key_from_x509, libspdm_ec_free,
                                    verify_public_ca_ec384, sizeof(verify_public_ca_ec384));
    unsigned rsa = extraction_faults(libspdm_rsa_get_public_key_from_x509, libspdm_rsa_free,
                                     public_rsa_usage, sizeof(public_rsa_usage));
    if (!ec || !rsa) return 1;
    calls = fail_at = 0;
    if (!neko_nv_spdm_public_verify_check_vectors() || outstanding) return 1;
    unsigned total = calls, samples = 0;
    // Public P384 and RSA3072 maths can make tens of thousands of native
    // allocator calls. Keep routine checks bounded: sample all first and
    // last 32, plus 128 uniformly spaced internal successful-path indices.
    for (unsigned i = 1; i <= total; ++i) {
        bool sample = i <= 32 || total - i < 32 ||
                      (uint64_t)i * 128 / total != (uint64_t)(i - 1) * 128 / total;
        if (!sample) continue;
        fail_at = i;
        calls = 0;
        if (neko_nv_spdm_public_verify_check_vectors() || outstanding || calls < fail_at) {
            fprintf(stderr, "Public verify allocation failure path %u failed (live=%u)\n", i, outstanding);
            return 1;
        }
        ++samples;
    }
    fail_at = 0;
    printf("Public P384/RSA3072 vectors, %u extraction fault paths (%u EC + %u RSA), "
           "%u of %u verification allocation faults passed (no trust acceptance)\n",
           ec + rsa, ec, rsa, samples, total);
    return 0;
}
