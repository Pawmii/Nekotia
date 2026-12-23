// dyntest — a dynamically linked Linux program: started through /lib/ld-musl-x86_64.so.1 (PT_INTERP), it
// uses libnekodyn.so (DT_NEEDED) and loads it again with dlopen. Exit code 0 when everything worked.
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int neko_add(int a, int b);
int neko_calls(void);
extern __thread int neko_tls;

int main(int argc, char** argv) {
    int failed = 0;
    if (neko_add(2, 3) != 5 || neko_calls() != 1) failed |= 1;
    neko_tls = 15;
    if (neko_add(1, 1) != 12) failed |= 2;
    void* h = dlopen("libnekodyn.so", RTLD_NOW);
    int (*mul)(int, int) = h ? (int (*)(int, int))dlsym(h, "neko_mul") : 0;
    if (!mul || mul(6, 7) != 42) failed |= 4;
    if (dlsym(h, "no_such_symbol")) failed |= 8;
    char text[32];
    snprintf(text, sizeof text, "%s", argv[0]);
    if (argc > 1 && strcmp(argv[1], "-v") == 0)
        printf("dyntest: %s, failed mask %d\n", failed ? "FAIL" : "ok", failed);
    return failed;
}
