// libnekodyn.so — a shared library for dyntest (the Linux layer's dynamic linking test).
__thread int neko_tls = 5;
static int calls;

int neko_add(int a, int b) {
    calls++;
    return a + b + neko_tls - 5;
}

int neko_mul(int a, int b) { return a * b; }
int neko_calls(void) { return calls; }
