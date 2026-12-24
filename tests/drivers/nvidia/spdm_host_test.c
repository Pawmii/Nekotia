// Host-only allocator harness for the exact freestanding adapter objects.
// Never linked into the signed driver. Test known-answer vectors and each
// allocation-failure path without firmware, secrets, or a GPU.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "spdm_os.h"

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
    if (!neko_nv_spdm_check() || outstanding) {
        fputs("SPDM standard vectors or allocation lifecycle failed\n", stderr);
        return 1;
    }
    calls = 0;
    if (!neko_nv_spdm_check_vectors() || outstanding) return 1;
    unsigned total = calls;
    for (fail_at = 1; fail_at <= total; ++fail_at) {
        calls = 0;
        if (neko_nv_spdm_check_vectors() || outstanding) {
            fprintf(stderr, "SPDM allocation failure path %u failed (live=%u)\n",
                    fail_at, outstanding);
            return 1;
        }
    }
    printf("SPDM standard vectors and %u allocation-failure paths passed\n", total);
    return 0;
}
