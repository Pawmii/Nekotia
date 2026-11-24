#!/bin/sh
# Mbed TLS 3.6 (TLS 1.2/1.3 for curl). Entropy: getrandom() — the kernel's ChaCha20 generator.
. "$(dirname "$0")/lib.sh"
need musl
fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.2/mbedtls-3.6.2.tar.bz2 8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca
unpack mbedtls-3.6.2.tar.bz2 mbedtls && cd "$WORK/mbedtls"
make -j"$JOBS" lib CC="$CC" AR="$AR" CFLAGS="-O2" >make.out 2>&1 || { tail -30 make.out; exit 1; }
make install DESTDIR="$SYSROOT" >/dev/null
mark mbedtls
