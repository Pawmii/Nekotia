#!/usr/bin/env bash
# Build the isolated open-source SDK, never executing any package code or test binary.
set -euo pipefail
mode=${1:-offline}
case "$mode" in offline|--fetch|--guest-overlay) ;; *) echo "usage: bash tests/drivers/nvidia/vkprobe-oss.sh [--fetch|--guest-overlay]" >&2; exit 2;; esac
cd "$(dirname "$0")/../../.."
base="$PWD/build/vkprobe-oss"; cache="$base/download"; lock=tests/drivers/nvidia/vkprobe-oss.lock
umask 077
for dir in build "$base" "$cache" "$base/home" "$base/tmp" "$base/cache"; do
    [[ ! -L "$dir" ]] || { echo "unexpected link: $dir" >&2; exit 1; }
    mkdir -p "$dir"
done
export HOME="$base/home" TMPDIR="$base/tmp" XDG_CACHE_HOME="$base/cache" LC_ALL=C
checked() { printf '%s  %s\n' "$1" "$2" | sha256sum --check --status; }
take() {
    local out=$1 sum=$2 url=$3 fallback=${4:-}
    [[ ! -L $out ]] || { echo "link is not a cache entry: $out" >&2; return 1; }
    if [[ ! -f $out ]]; then
        [[ $mode == --fetch ]] || { echo "missing $out; rerun explicitly with --fetch" >&2; return 1; }
        local tmp; tmp=$(mktemp "$cache/.fetch.XXXXXXXX")
        if ! curl -q --proto '=https' --proto-redir '=https' -fLsS --retry 2 --max-time 180 "$url" -o "$tmp"; then
            [[ -n $fallback ]] && curl -q --proto '=https' --proto-redir '=https' -fLsS --max-time 180 "$fallback" -o "$tmp" || return 1
        fi
        checked "$sum" "$tmp" || { echo "digest mismatch: $url" >&2; return 1; }
        mv -- "$tmp" "$out"
    fi
    checked "$sum" "$out" || { echo "digest mismatch: $out" >&2; return 1; }
}
commit=29f979ee5aa58b7b005f805ea8df7a855c39ff37
take "$cache/Khronos.tar.gz" dfc96c55d7e481c42b917706ff52205d47c0f0957c8c2a60766ee781f16d18bd \
    "https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/$commit"
while read -r name version sha path; do
    [[ $name == \#* || -z $name ]] && continue
    take "$cache/$name.deb" "$sha" "https://deb.debian.org/debian/$path" \
         "https://snapshot.debian.org/archive/debian/20260712T000000Z/$path"
done < "$lock"

# Fresh ignored directory per invocation; never clobber user-provided staging or follow old output links.
work=$(mktemp -d "$base/sdk.XXXXXXXX"); sdk="$work/sdk"; lib="$work/lib64"; pkg="$work/pkg"
mkdir -p "$work/headers" "$sdk/include" "$sdk/crt" "$sdk/licenses" "$lib"
bsdtar -xzf "$cache/Khronos.tar.gz" -C "$work/headers" --strip-components=1
while read -r name version sha path; do
    [[ $name == \#* || -z $name ]] && continue
    mkdir -p "$pkg/$name"
    member=$(bsdtar -tf "$cache/$name.deb" | grep -E '^data\.tar\.[a-z0-9]+$')
    bsdtar -xOf "$cache/$name.deb" "$member" | bsdtar -xf - -C "$pkg/$name"
    cp "$pkg/$name/usr/share/doc/$name/copyright" "$sdk/licenses/$name.copyright"
done < "$lock"
cp -a "$pkg/libc6-dev/usr/include/." "$pkg/linux-libc-dev/usr/include/." "$work/headers/include/." "$sdk/include/"
incs="$pkg/libclang-common-14-dev/usr/lib/llvm-14/lib/clang/14.0.6/include"
cp "$incs"/{stddef.h,stdarg.h,__stddef_max_align_t.h} "$sdk/include/"
cp "$pkg/libc6-dev/usr/lib/x86_64-linux-gnu"/{crt1.o,crti.o,crtn.o} "$sdk/crt/"
cp "$pkg/libc6/lib/x86_64-linux-gnu"/{ld-linux-x86-64.so.2,libc.so.6,libm.so.6} "$lib/"
cp "$pkg/libvulkan1/usr/lib/x86_64-linux-gnu/libvulkan.so.1.3.239" "$lib/libvulkan.so.1"
cp -R "$work/headers/LICENSES" "$work/headers/LICENSE.md" "$sdk/licenses/"
make --no-print-directory -f tests/drivers/nvidia/vkprobe.mk SDK="$sdk" LIB="$lib" OUT="$work/out" vkprobe
llvm-readelf --wide --program-headers --dynamic-table "$work/out/vkprobe" > "$work/vkprobe.readelf"
llvm-nm --dynamic --undefined-only "$work/out/vkprobe" > "$work/vkprobe.imports"
grep -E 'Requesting program interpreter|NEEDED' "$work/vkprobe.readelf"
grep -E 'vkEnumeratePhysicalDevices|vkCreateDevice|vkCmdCopyImageToBuffer|vkWaitForFences|vkCreateGraphicsPipelines|vkCreateShaderModule|vkCmdDraw' "$work/vkprobe.imports"
echo "ELF built, NOT executed. Reproducible fixture directory: $work"
if [[ $mode == --guest-overlay ]]; then
    # Only the four pinned OSS ELF objects, the locally-built probe, a test marker and license texts.
    # Use Debian's default loader search directory as well as the ELF interpreter's exact path.
    stage="$work/guest"
    dirs="$stage/lib/x86_64-linux-gnu"
    mkdir -p "$stage/bin" "$stage/etc" "$stage/lib64" "$dirs" "$stage/usr/share/licenses/vkprobe"
    cp "$lib/ld-linux-x86-64.so.2" "$stage/lib64/"
    cp "$lib"/{libc.so.6,libm.so.6,libvulkan.so.1} "$dirs/"
    cp "$work/out/vkprobe" "$stage/bin/vkprobe"
    cp -R "$sdk/licenses/." "$stage/usr/share/licenses/vkprobe/"
    printf 'OSS glibc/Vulkan loader only; no ICD\n' > "$stage/etc/vkprobe-loader-test"
    tar --format=ustar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf "$work/guest.tar" -C "$stage" .
    mv -fT "$work/guest.tar" "$base/guest-overlay.tar"
    echo "private integration overlay: $base/guest-overlay.tar"
fi
