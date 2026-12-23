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
HOSTTOOLS=$PORTS/host
export PATH="$SYSROOT/bin:$HOSTTOOLS/bin:$PATH"

# fetch URL SHA256 [MIRROR ...] → $SRC/<file>
fetch() {
    local primary=$1 sum=$2 file=$SRC/$(basename "$1") url
    shift 2
    if [ -f "$file" ] && echo "$sum  $file" | sha256sum -c --quiet -; then
        return 0
    fi
    for url in "$primary" "$@"; do
        echo "ports: downloading $url"
        if curl -fsSL --connect-timeout 10 -o "$file.part" "$url" &&
           echo "$sum  $file.part" | sha256sum -c --quiet -; then
            mv "$file.part" "$file"
            return 0
        fi
        rm -f "$file.part"
    done
    echo "ports: could not download a verified copy of $primary" >&2
    return 1
}

# unpack FILE DIR → a fresh $WORK/DIR
unpack() {
    rm -rf "$WORK/$2"
    mkdir -p "$WORK/$2"
    tar -xf "$SRC/$1" -C "$WORK/$2" --strip-components=1
}

# done NAME: mark a port as installed
mark() { touch "$SYSROOT/.port-$1"; }

# autotools CONFIGURE-ARGS…: a cross build of the unpacked package in the current directory.
autotools() {
    ./configure --host=x86_64-linux-musl --prefix="$SYSROOT" --disable-shared --enable-static \
        CPPFLAGS="-I$SYSROOT/include" LDFLAGS="-L$SYSROOT/lib" CFLAGS="-O2" "$@" >configure.out 2>&1 ||
        { tail -30 configure.out; tail -40 config.log 2>/dev/null; exit 1; }
    make -j"$JOBS" >make.out 2>&1 || { tail -40 make.out; exit 1; }
    make install >/dev/null 2>&1 || make install
}

need() { [ -f "$SYSROOT/.port-$1" ] || "$(dirname "$0")/$1.sh"; }
