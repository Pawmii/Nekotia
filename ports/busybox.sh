#!/bin/sh
# BusyBox 1.36: ash and ~300 tools in one static binary. Applets run inside it (FEATURE_SH_STANDALONE:
# `ls` in ash is busybox's ls through /proc/self/exe), so /bin needs only /bin/busybox.
. "$(dirname "$0")/lib.sh"
need musl
need linux-headers
fetch https://busybox.net/downloads/busybox-1.36.1.tar.bz2 b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
unpack busybox-1.36.1.tar.bz2 busybox && cd "$WORK/busybox"
make defconfig HOSTCC=cc >/dev/null
set_config() { sed -i "s/^# $1 is not set$/$1=y/; s/^$1=.*/$1=$2/" .config; grep -q "^$1=" .config || echo "$1=$2" >> .config; }
set_config CONFIG_STATIC y
set_config CONFIG_FEATURE_SH_STANDALONE y
set_config CONFIG_FEATURE_PREFER_APPLETS y
set_config CONFIG_FEATURE_SH_NOFORK y
# Needs kernel interfaces the layer does not have (or musl lacks): out. Line editing needs a raw-mode console.
for off in CONFIG_FEATURE_EDITING CONFIG_TC CONFIG_FEATURE_TC_INGRESS CONFIG_SELINUX CONFIG_PAM CONFIG_FEATURE_MOUNT_NFS CONFIG_NSENTER CONFIG_UNSHARE \
           CONFIG_FEATURE_INETD_RPC CONFIG_SEEDRNG; do
    sed -i "s/^$off=y/# $off is not set/" .config
done
yes "" | make oldconfig HOSTCC=cc >/dev/null 2>&1
make -j"$JOBS" CC="$CC" HOSTCC=cc AR="$AR" STRIP="$STRIP" CROSS_COMPILE= busybox >make.out 2>&1 ||
    { grep -E "error" make.out | head -20; exit 1; }
cp busybox "$SYSROOT/bin/busybox"
mark busybox
