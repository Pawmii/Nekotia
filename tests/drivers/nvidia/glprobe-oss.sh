#!/usr/bin/env bash
# Explicitly build only open SDK/runtime artifacts and the headless client. Never execute it.
set -euo pipefail
mode=${1:-offline}; guest=0
case "$mode" in
    offline|--fetch) ;;
    --guest-overlay) mode=offline; guest=1 ;;
    *) echo "usage: $0 [--fetch|--guest-overlay]" >&2; exit 2;;
esac
cd "$(dirname "$0")/../../.."
base="$PWD/build/glprobe-oss"; cache="$base/download"
umask 077
for dir in build "$base" "$cache" "$base/home" "$base/tmp" "$base/cache"; do
    [[ ! -L "$dir" ]] || { echo "unexpected link: $dir" >&2; exit 1; }
    mkdir -p "$dir"
done
export HOME="$base/home" TMPDIR="$base/tmp" XDG_CACHE_HOME="$base/cache" LC_ALL=C
# The shared Vulkan recipe pins Debian glibc, Vulkan and Khronos headers.
vklog=$(mktemp "$base/vulkan-sdk.XXXXXXXX")
bash tests/drivers/nvidia/vkprobe-oss.sh "$mode" | tee "$vklog"
vulkan=$(sed -n 's/^ELF built, NOT executed. Reproducible fixture directory: //p' "$vklog")
[[ $vulkan == "$PWD/build/vkprobe-oss/sdk."* && -d "$vulkan/sdk" ]] || { echo "unexpected Vulkan SDK path" >&2; exit 1; }
work=$(mktemp -d "$base/sdk.XXXXXXXX"); sdk="$work/sdk"; lib="$work/lib64"; pkg="$work/pkg"
mkdir -p "$work/out" "$pkg"
cp -a "$vulkan/sdk" "$sdk"; cp -a "$vulkan/lib64" "$lib"
checked() { printf '%s  %s\n' "$1" "$2" | sha256sum --check --status; }
while read -r name version sha path; do
    [[ $name == \#* || -z $name ]] && continue
    file="$cache/$name.deb"
    [[ ! -L $file ]] || { echo "link is not a cache entry: $file" >&2; exit 1; }
    if [[ ! -f $file ]]; then
        [[ $mode == --fetch ]] || { echo "missing $file; rerun explicitly with --fetch" >&2; exit 1; }
        tmp=$(mktemp "$cache/.fetch.XXXXXXXX")
        if ! curl -q --proto '=https' --proto-redir '=https' -fLsS --retry 2 --max-time 180 "https://deb.debian.org/debian/$path" -o "$tmp"; then
            curl -q --proto '=https' --proto-redir '=https' -fLsS --max-time 180 "https://snapshot.debian.org/archive/debian/20260712T000000Z/$path" -o "$tmp"
        fi
        checked "$sha" "$tmp" || { echo "digest mismatch: $path" >&2; exit 1; }
        mv -- "$tmp" "$file"
    fi
    checked "$sha" "$file" || { echo "digest mismatch: $file" >&2; exit 1; }
    mkdir -p "$pkg/$name"
    member=$(bsdtar -tf "$file" | grep -E '^data\.tar\.[a-z0-9]+$')
    bsdtar -xOf "$file" "$member" | bsdtar -xf - -C "$pkg/$name"
    cp "$pkg/$name/usr/share/doc/$name/copyright" "$sdk/licenses/$name.copyright"
done < tests/drivers/nvidia/glprobe-oss.lock
cp -a "$pkg/libegl-dev/usr/include/." "$pkg/libgl-dev/usr/include/." "$sdk/include/"
cp "$pkg/libegl1/usr/lib/x86_64-linux-gnu/libEGL.so.1.1.0" "$lib/libEGL.so.1"
cp "$pkg/libglvnd0/usr/lib/x86_64-linux-gnu/libGLdispatch.so.0.0.0" "$lib/libGLdispatch.so.0"
cp "$pkg/libopengl0/usr/lib/x86_64-linux-gnu/libOpenGL.so.0.0.0" "$lib/libOpenGL.so.0"
CC=${CROSS_CLANG:-clang} SOURCE_DATE_EPOCH=0
export SOURCE_DATE_EPOCH
if [[ $guest == 1 ]]; then
    # Separate truly OSS-only client, without Vulkan, an OpenGL context, or
    # vendor runtime. Keep previous private GL and compositor builds intact.
    "$CC" --target=x86_64-linux-gnu --sysroot="$sdk" -fuse-ld=lld \
        -std=c11 -O2 -Wall -Wextra -Werror -fno-ident -fno-pie -no-pie -fno-stack-protector -nostdinc -nostdlib \
        -isystem "$sdk/include" -isystem "$sdk/include/x86_64-linux-gnu" \
        -Wl,--build-id=sha1 -Wl,--dynamic-linker,/lib64/ld-linux-x86-64.so.2 -Wl,-rpath-link,"$lib" \
        "$sdk/crt/crt1.o" "$sdk/crt/crti.o" tests/drivers/nvidia/glprobe-loader.c \
        "$lib/libEGL.so.1" "$lib/libc.so.6" "$sdk/crt/crtn.o" -o "$work/out/eglprobe"
    sha256sum "$work/out/eglprobe"
    llvm-readelf --wide --program-headers --dynamic-table "$work/out/eglprobe" > "$work/eglprobe.readelf"
    llvm-nm --dynamic --undefined-only "$work/out/eglprobe" > "$work/eglprobe.imports"
    grep -E 'Requesting program interpreter|NEEDED' "$work/eglprobe.readelf"
    grep -E 'eglQueryString|eglGetProcAddress|eglGetError|eglGetCurrent(Display|Context)' "$work/eglprobe.imports"
    stage="$work/guest"; dirs="$stage/lib/x86_64-linux-gnu"
    mkdir -p "$stage/bin" "$stage/lib64" "$dirs" "$stage/usr/share/licenses/eglprobe" \
        "$stage/etc/glvnd/egl_vendor.d" "$stage/usr/share/glvnd/egl_vendor.d"
    cp "$lib/ld-linux-x86-64.so.2" "$stage/lib64/"
    cp "$lib"/{libc.so.6,libEGL.so.1,libGLdispatch.so.0} "$dirs/"
    cp "$work/out/eglprobe" "$stage/bin/"
    cp "$sdk/licenses"/{libc6,libc6-dev,libegl-dev,libegl1,libglvnd0}.copyright "$stage/usr/share/licenses/eglprobe/"
    printf 'OSS glibc/GLVND EGL loader only; no vendor\n' > "$stage/etc/eglprobe-loader-test"
    tar --format=ustar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf "$work/guest.tar" -C "$stage" .
    mv -fT "$work/guest.tar" "$base/guest-overlay.tar"
    echo "EGL ELF built, NOT executed. Reproducible fixture directory: $work"
    echo "OSS integration overlay: $base/guest-overlay.tar"
    exit 0
fi
"$CC" --target=x86_64-linux-gnu --sysroot="$sdk" -fuse-ld=lld \
    -std=c11 -O2 -Wall -Wextra -Werror -fno-ident -fno-pie -no-pie -fno-stack-protector -nostdinc -nostdlib \
    -isystem "$sdk/include" -isystem "$sdk/include/x86_64-linux-gnu" \
    -Wl,--build-id=sha1 -Wl,--dynamic-linker,/lib64/ld-linux-x86-64.so.2 -Wl,-rpath-link,"$lib" \
    "$sdk/crt/crt1.o" "$sdk/crt/crti.o" tests/drivers/nvidia/glprobe.c \
    "$lib/libEGL.so.1" "$lib/libOpenGL.so.0" "$lib/libvulkan.so.1" "$lib/libc.so.6" "$sdk/crt/crtn.o" \
    -o "$work/out/glprobe"
sha256sum "$work/out/glprobe"
llvm-readelf --wide --program-headers --dynamic-table "$work/out/glprobe" > "$work/glprobe.readelf"
llvm-nm --dynamic --undefined-only "$work/out/glprobe" > "$work/glprobe.imports"
grep -E 'Requesting program interpreter|NEEDED' "$work/glprobe.readelf"
grep -E 'eglCreatePbufferSurface|eglCreateContext|eglGetProcAddress|glCompileShader|glDrawArrays|glReadPixels|glClientWaitSync|vkEnumeratePhysicalDevices' "$work/glprobe.imports"
echo "GL ELF built, NOT executed. Reproducible fixture directory: $work"
