# Shared helpers for ports/*.sh: Linux programs and libraries built against musl, run through Nekotia's Linux
# compatibility layer (runtime/src/core/linux.cpp). Sources are downloaded once into build/ports/src (checked
# against the sha256 pinned in each script), built in build/ports/work, installed into build/sysroot.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PORTS=$ROOT/build/ports
SYSROOT=$ROOT/build/sysroot
SRC=$PORTS/src
WORK=$PORTS/work
JOBS=${JOBS:-$(nproc)}
mkdir -p "$SRC" "$WORK" "$SYSROOT/bin" "$SYSROOT/lib" "$SYSROOT/include"

export CC="$SYSROOT/bin/neko-cc" CXX="$SYSROOT/bin/neko-c++" AR=llvm-ar RANLIB=llvm-ranlib STRIP=llvm-strip NM=llvm-nm
export PKG_CONFIG_LIBDIR="$SYSROOT/lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR=
export PATH="$SYSROOT/bin:$PATH"

# fetch URL SHA256 → $SRC/<file>
fetch() {
    local url=$1 sum=$2 file=$SRC/$(basename "$1")
    if [ ! -f "$file" ]; then
        echo "ports: downloading $url"
        curl -sSL --fail -o "$file.part" "$url"
        mv "$file.part" "$file"
    fi
    echo "$sum  $file" | sha256sum -c --quiet - || { echo "ports: checksum mismatch for $file"; exit 1; }
}

# unpack FILE DIR → a fresh $WORK/DIR
unpack() {
    rm -rf "$WORK/$2"
    mkdir -p "$WORK/$2"
    tar -xf "$SRC/$1" -C "$WORK/$2" --strip-components=1
}

# done NAME: mark a port as installed
mark() { touch "$SYSROOT/.port-$1"; }
