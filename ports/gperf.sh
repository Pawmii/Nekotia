#!/bin/sh
# GNU gperf 3.1: a build tool (NetSurf's libhubbub and libdom generate code with it), built for the host.
. "$(dirname "$0")/lib.sh"
fetch https://ftp.gnu.org/pub/gnu/gperf/gperf-3.1.tar.gz 588546b945bba4b70b6a3a616e80b4ab466e3f33024a352fc2198112cdbb3ae2
unpack gperf-3.1.tar.gz gperf && cd "$WORK/gperf"
env -u CC -u CXX -u AR -u RANLIB CXXFLAGS="-O2 -std=gnu++11" ./configure --prefix="$HOSTTOOLS" >/dev/null
env -u CC -u CXX -u AR -u RANLIB make -j"$JOBS" >/dev/null 2>&1 && make install >/dev/null 2>&1
mark gperf
