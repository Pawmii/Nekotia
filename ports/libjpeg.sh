#!/bin/sh
. "$(dirname "$0")/lib.sh"
need musl
fetch https://www.ijg.org/files/jpegsrc.v9f.tar.gz 04705c110cb2469caa79fb71fba3d7bf834914706e9641a4589485c1f832565b
unpack jpegsrc.v9f.tar.gz libjpeg && cd "$WORK/libjpeg"
autotools
mark libjpeg
