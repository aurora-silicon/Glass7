#!/bin/sh
# Build the pure-userspace g7ntfs helper (and optionally libntfs-3g 2022.10.3)
# into a caller-supplied private directory outside Git. Never uses sudo or FUSE.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
NTFS3G_TAG="2022.10.3"
NTFS3G_COMMIT="78414d93613532fd82f3a82aba5d4a1c32898781"
NTFS3G_REPO="https://github.com/tuxera/ntfs-3g.git"

PREFIX=""
OUT_BIN=""
BUILD_NTFS3G=0

usage() {
    cat >&2 <<EOF
Usage: $0 --out PATH [--ntfs3g-prefix DIR] [--build-ntfs3g]

Options:
  --out PATH             Output path for compiled g7ntfs binary (must be outside Git)
  --ntfs3g-prefix DIR    Prefix containing libntfs-3g headers/lib (or target prefix if --build-ntfs3g)
  --build-ntfs3g         Fetch and build pinned Tuxera ntfs-3g $NTFS3G_TAG into --ntfs3g-prefix (pure userspace, no FUSE)
EOF
    exit 2
}

while [ $# -gt 0 ]; do
    case "$1" in
        --out)
            [ $# -ge 2 ] || usage
            OUT_BIN=$2
            shift 2
            ;;
        --ntfs3g-prefix)
            [ $# -ge 2 ] || usage
            PREFIX=$2
            shift 2
            ;;
        --build-ntfs3g)
            BUILD_NTFS3G=1
            shift
            ;;
        -h|--help)
            usage
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage
            ;;
    esac
done

[ -n "$OUT_BIN" ] || usage

# Refuse placing generated binaries or prefixes inside any Git working tree.
check_outside_git() {
    target=$1
    dir=$target
    while [ ! -d "$dir" ] && [ "$dir" != "/" ] && [ "$dir" != "." ]; do
        dir=$(dirname -- "$dir")
    done
    abs=$(CDPATH= cd -- "$dir" && pwd)
    cur=$abs
    while :; do
        if [ -e "$cur/.git" ]; then
            echo "Refusing output path inside a Git repository: $target" >&2
            exit 1
        fi
        parent=$(dirname -- "$cur")
        [ "$parent" = "$cur" ] && break
        cur=$parent
    done
}

check_outside_git "$OUT_BIN"

if [ "$BUILD_NTFS3G" -eq 1 ]; then
    [ -n "$PREFIX" ] || { echo "--build-ntfs3g requires --ntfs3g-prefix DIR" >&2; exit 2; }
    check_outside_git "$PREFIX"
    mkdir -p -m 0700 "$PREFIX"
    PREFIX=$(CDPATH= cd -- "$PREFIX" && pwd)
    SRC_PARENT=$(dirname -- "$PREFIX")/src
    SRC_DIR="$SRC_PARENT/ntfs-3g-$NTFS3G_TAG"
    mkdir -p -m 0700 "$SRC_PARENT"
    if [ ! -d "$SRC_DIR/.git" ]; then
        git clone --depth 1 --branch "$NTFS3G_TAG" "$NTFS3G_REPO" "$SRC_DIR"
    fi
    ACTUAL_COMMIT=$(git -C "$SRC_DIR" rev-parse HEAD)
    if [ "$ACTUAL_COMMIT" != "$NTFS3G_COMMIT" ]; then
        echo "Unexpected ntfs-3g commit: $ACTUAL_COMMIT (expected $NTFS3G_COMMIT)" >&2
        exit 1
    fi
    (
        cd "$SRC_DIR"
        if [ ! -x ./configure ]; then
            LIBTOOLIZE=$(command -v glibtoolize || command -v libtoolize)
            export LIBTOOLIZE
            ./autogen.sh
        fi
        ./configure \
            --prefix="$PREFIX" \
            --disable-ntfs-3g \
            --enable-ntfsprogs \
            --disable-mount-helper \
            --disable-ldconfig \
            --disable-mtab \
            --disable-plugins \
            --disable-nfconv \
            --disable-shared \
            --enable-static
        make -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
        make install \
            rootlibdir="$PREFIX/lib" \
            rootsbindir="$PREFIX/sbin" \
            rootbindir="$PREFIX/bin"
    )
fi

CFLAGS=""
LIBS=""
if [ -n "$PREFIX" ]; then
    if [ ! -f "$PREFIX/include/ntfs-3g/volume.h" ]; then
        echo "Missing libntfs-3g headers under $PREFIX/include/ntfs-3g" >&2
        exit 1
    fi
    CFLAGS="-I$PREFIX/include"
    if [ -f "$PREFIX/lib/libntfs-3g.a" ]; then
        LIBS="$PREFIX/lib/libntfs-3g.a"
    else
        LIBS="-L$PREFIX/lib -lntfs-3g"
    fi
elif command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libntfs-3g; then
    CFLAGS=$(pkg-config --cflags libntfs-3g)
    LIBS=$(pkg-config --libs libntfs-3g)
else
    echo "libntfs-3g not found. Provide --ntfs3g-prefix DIR (optionally with --build-ntfs3g)." >&2
    exit 1
fi

OUT_DIR=$(dirname -- "$OUT_BIN")
mkdir -p -m 0700 "$OUT_DIR"

CC_BIN=${CC:-clang}
# shellcheck disable=SC2086
"$CC_BIN" -std=c11 -O2 -Wall -Wextra -Werror \
    -D_DARWIN_C_SOURCE \
    $CFLAGS \
    -o "$OUT_BIN" \
    "$SCRIPT_DIR/g7ntfs.c" \
    $LIBS

chmod 0700 "$OUT_BIN"
echo "Built $OUT_BIN"
