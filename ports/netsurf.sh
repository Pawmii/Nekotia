#!/bin/sh
# NetSurf 3.11, the browser: its own HTML/CSS engine, Duktape JavaScript, curl + Mbed TLS for HTTP(S), the
# framebuffer front end drawing through libnsfb — with a Nekotia surface (ports/netsurf/nekotia.c) that is a
# window on the desktop. Installs build/sysroot/bin/netsurf and build/sysroot/share/netsurf (resources).
. "$(dirname "$0")/lib.sh"
need gperf
need curl
need libpng
need libjpeg
need expat
fetch https://download.netsurf-browser.org/netsurf/releases/source-full/netsurf-all-3.11.tar.gz 4dea880ff3c2f698bfd62c982b259340f9abcd7f67e6c8eb2b32c61f71644b7b
unpack netsurf-all-3.11.tar.gz netsurf
cd "$WORK/netsurf"
cp "$ROOT/ports/netsurf/nekotia.c" libnsfb/src/surface/
sed -i 's/^SURFACE_HANDLER_yes := surface.c ram.c$/SURFACE_HANDLER_yes := surface.c ram.c nekotia.c/' libnsfb/src/surface/Makefile
cat > netsurf/Makefile.config <<CFG
NETSURF_FB_FRONTEND := nekotia
NETSURF_FB_FONTLIB := internal
NETSURF_USE_OPENSSL := NO
NETSURF_USE_DUKTAPE := YES
NETSURF_USE_PNG := YES
NETSURF_USE_JPEG := YES
NETSURF_USE_BMP := YES
NETSURF_USE_GIF := YES
NETSURF_USE_NSSVG := YES
NETSURF_USE_ROSPRITE := NO
NETSURF_USE_WEBP := NO
NETSURF_USE_RSVG := NO
NETSURF_USE_VIDEO := NO
NETSURF_USE_HARU_PDF := NO
NETSURF_USE_UTF8PROC := YES
NETSURF_USE_NSPSL := YES
NETSURF_USE_NSLOG := NO
NETSURF_FB_RESPATH := /usr/share/netsurf
NETSURF_FRAMEBUFFER_RESOURCES := /usr/share/netsurf
CFLAGS += -I$SYSROOT/include -Wno-error
LDFLAGS += -L$SYSROOT/lib
CFG
make -j"$JOBS" TARGET=framebuffer HOST=x86_64-linux-musl BUILD=x86_64-pc-linux-gnu \
    CC="$CC" BUILD_CC=cc PREFIX=/usr Q= >make.out 2>&1 || { grep -E "error|Error" make.out | head -30; tail -20 make.out; exit 1; }
cp netsurf/nsfb "$SYSROOT/bin/netsurf"
rm -rf "$SYSROOT/share/netsurf" && mkdir -p "$SYSROOT/share/netsurf"
cp -rL netsurf/frontends/framebuffer/res/. "$SYSROOT/share/netsurf/"
mark netsurf
echo "ports: netsurf in $SYSROOT/bin/netsurf"
