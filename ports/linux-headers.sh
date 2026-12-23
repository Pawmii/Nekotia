#!/bin/sh
# The Linux UAPI headers (linux/, asm/, asm-generic/, mtd/…): constants and structures programs compile against.
# Taken from the host (Arch: linux-api-headers, Debian: linux-libc-dev); they describe the Linux ABI the layer speaks.
. "$(dirname "$0")/lib.sh"
for d in linux asm asm-generic mtd scsi sound video drm misc; do
    [ -d "/usr/include/$d" ] && cp -r "/usr/include/$d" "$SYSROOT/include/"
done
[ -f "$SYSROOT/include/linux/version.h" ] || { echo "ports: no Linux headers in /usr/include"; exit 1; }
mark linux-headers
