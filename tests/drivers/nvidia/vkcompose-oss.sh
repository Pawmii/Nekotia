#!/usr/bin/env bash
set -euo pipefail
mode=${1:-offline}; case "$mode" in offline|--fetch|--guest-overlay) ;; *) exit 2;; esac
cd "$(dirname "$0")/../../.."
umask 077
base="$PWD/build/vkcompose-oss"
for dir in build "$base" "$base/home" "$base/tmp" "$base/cache"; do
    [[ ! -L "$dir" ]] || exit 1; mkdir -p "$dir"
done
export HOME="$base/home" TMPDIR="$base/tmp" XDG_CACHE_HOME="$base/cache" LC_ALL=C SOURCE_DATE_EPOCH=0
python3 tests/drivers/nvidia/vkcompose-shader-check.py
log=$(mktemp "$base/sdk-log.XXXXXXXX")
bash tests/drivers/nvidia/vkprobe-oss.sh "$([[ $mode == --fetch ]] && echo --fetch || echo offline)" | tee "$log"
vulkan=$(sed -n 's/^ELF built, NOT executed. Reproducible fixture directory: //p' "$log")
[[ $vulkan == "$PWD/build/vkprobe-oss/sdk."* && -d "$vulkan/sdk" ]] || exit 1
work=$(mktemp -d "$base/build.XXXXXXXX"); sdk="$vulkan/sdk"; lib="$vulkan/lib64"
cc=${CROSS_CLANG:-clang}; mkdir -p "$work/out"
"$cc" --target=x86_64-linux-gnu --sysroot="$sdk" -fuse-ld=lld -std=c11 -O2 -Wall -Wextra -Werror \
    -fno-ident -fno-pie -no-pie -fno-stack-protector -nostdinc -nostdlib \
    -isystem "$sdk/include" -isystem "$sdk/include/x86_64-linux-gnu" \
    -Wl,--build-id=sha1 -Wl,--dynamic-linker,/lib64/ld-linux-x86-64.so.2 -Wl,-rpath-link,"$lib" \
    "$sdk/crt/crt1.o" "$sdk/crt/crti.o" tests/drivers/nvidia/vkcompose.c tests/drivers/nvidia/vkcompose-protocol.c \
    "$lib/libvulkan.so.1" "$lib/libc.so.6" "$sdk/crt/crtn.o" -o "$work/out/vkcompose"
sha256sum "$work/out/vkcompose"
llvm-readelf --wide --program-headers --dynamic-table "$work/out/vkcompose" > "$work/elf.txt"
llvm-nm --dynamic --undefined-only "$work/out/vkcompose" > "$work/imports.txt"
grep -E 'vkCreateComputePipelines|vkCmdDispatch|vkCmdCopyImageToBuffer|vkWaitForFences' "$work/imports.txt"
echo "vkcompose ELF built, NOT executed: $work/out/vkcompose"
if [[ $mode == --guest-overlay ]]; then
    stage="$work/guest"; dir="$stage/lib/x86_64-linux-gnu"
    mkdir -p "$stage/bin" "$stage/etc" "$stage/lib64" "$dir" "$stage/usr/share/licenses/vkcompose"
    cp "$lib/ld-linux-x86-64.so.2" "$stage/lib64/"
    cp "$lib"/{libc.so.6,libm.so.6,libvulkan.so.1} "$dir/"
    cp "$work/out/vkcompose" "$stage/bin/"
    cp -R "$sdk/licenses/." "$stage/usr/share/licenses/vkcompose/"
    printf 'native surface IPC only; no vendor ICD\n' > "$stage/etc/vkcompose-transport-test"
    tar --format=ustar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf "$work/guest.tar" -C "$stage" .
    mv -fT "$work/guest.tar" "$base/guest-overlay.tar"
fi
