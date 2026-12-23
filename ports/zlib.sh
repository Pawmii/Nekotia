#!/bin/sh
. "$(dirname "$0")/lib.sh"
need musl
fetch https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
unpack zlib-1.3.1.tar.gz zlib && cd "$WORK/zlib"
CFLAGS=-O2 ./configure --static --prefix="$SYSROOT" >/dev/null
make -j"$JOBS" libz.a >/dev/null && make install >/dev/null
mark zlib
