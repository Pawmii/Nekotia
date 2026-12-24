// Host-only public DER parse/allocator harness. Not a trust validation test.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "spdm_x509_os.h"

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
int main(void)
{
    if (!neko_nv_spdm_x509_check() || outstanding) {
        fputs("Public DER metadata vectors or lifecycle failed\n", stderr);
        return 1;
    }
    calls = 0;
    if (!neko_nv_spdm_x509_check_vectors() || outstanding) return 1;
    unsigned total = calls;
    for (fail_at = 1; fail_at <= total; ++fail_at) {
        calls = 0;
        if (neko_nv_spdm_x509_check_vectors() || outstanding) {
            fprintf(stderr, "DER allocation failure path %u failed (live=%u)\n", fail_at, outstanding);
            return 1;
        }
    }
    printf("Public DER metadata vectors and %u allocation-failure paths passed (no trust verification)\n", total);
    return 0;
}
