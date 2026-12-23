#!/bin/sh
. "$(dirname "$0")/lib.sh"
need zlib
fetch https://download.sourceforge.net/libpng/libpng-1.6.43.tar.xz 6a5ca0652392a2d7c9db2ae5b40210843c0bbc081cbd410825ab00cc59f14a6c
unpack libpng-1.6.43.tar.xz libpng && cd "$WORK/libpng"
autotools --disable-tests --disable-tools
mark libpng
