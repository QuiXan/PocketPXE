#!/bin/sh
# Build one static musl pocketpxe binary.
#
# Usage: scripts/build.sh TARGET
#   TARGET is one of: x86_64 x86 armhf arm64
#
# The cross GCC is only used as a compiler driver.  Headers, startup files
# and libc come from the musl packages in vendor/musl (or MUSL_PACKAGE_DIR),
# so the resulting executable is linked against musl, not glibc.
#
# Environment:
#   OUT=FILE             output path (default dist/pocketpxe-linux-$TARGET)
#   BUILD_ROOT=DIR       scratch directory (default build)
#   MUSL_PACKAGE_DIR=DIR directory containing the musl .deb files
#   KEEP_WORK=1          keep the temporary dnsmasq build tree
#   JOBS=N               parallel make jobs
set -eu

PROJ=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TARGET=${1:-}

case "$TARGET" in
    x86_64)
        CROSS=${CROSS_COMPILE:-x86_64-linux-gnu-}
        TRIPLE=x86_64-linux-musl
        DEB_ARCH=amd64
        KERNEL_INC=${KERNEL_INC:-/usr/x86_64-linux-gnu/include}
        ARCH_CFLAGS="-march=x86-64 -mtune=generic"
        PAGE_CFLAGS=""
        ;;
    x86)
        CROSS=${CROSS_COMPILE:-i686-linux-gnu-}
        TRIPLE=i386-linux-musl
        DEB_ARCH=i386
        KERNEL_INC=${KERNEL_INC:-/usr/i686-linux-gnu/include}
        ARCH_CFLAGS="-march=i686 -mtune=generic"
        PAGE_CFLAGS=""
        ;;
    armhf)
        CROSS=${CROSS_COMPILE:-arm-linux-gnueabihf-}
        TRIPLE=arm-linux-musleabihf
        DEB_ARCH=armhf
        KERNEL_INC=${KERNEL_INC:-/usr/arm-linux-gnueabihf/include}
        ARCH_CFLAGS="-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard"
        PAGE_CFLAGS=""
        ;;
    arm64)
        CROSS=${CROSS_COMPILE:-aarch64-linux-gnu-}
        TRIPLE=aarch64-linux-musl
        DEB_ARCH=arm64
        KERNEL_INC=${KERNEL_INC:-/usr/aarch64-linux-gnu/include}
        ARCH_CFLAGS=""
        # Android 15+ arm64 devices can use 16 KiB pages.
        PAGE_CFLAGS="-Wl,-z,max-page-size=16384"
        ;;
    *)
        echo "usage: $0 {x86_64|x86|armhf|arm64}" >&2
        exit 2
        ;;
esac

REALCC=${CROSS}gcc
MUSL_VERSION=${MUSL_VERSION:-1.2.6-2}
MUSL_PACKAGE_DIR=${MUSL_PACKAGE_DIR:-"$PROJ/vendor/musl"}
BUILD_ROOT=${BUILD_ROOT:-"$PROJ/build"}
SYSROOT="$BUILD_ROOT/musl-$TARGET"
WORK="$BUILD_ROOT/work-$TARGET"
OUT=${OUT:-"$PROJ/dist/pocketpxe-linux-$TARGET"}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}

if ! command -v "$REALCC" >/dev/null 2>&1; then
    echo "missing cross compiler: $REALCC" >&2
    echo "install the Debian cross gcc package for $TARGET" >&2
    exit 1
fi
if ! command -v dpkg-deb >/dev/null 2>&1; then
    echo "missing dpkg-deb (needed to extract the musl sysroot)" >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "missing python3 (needed to embed autoexec.ipxe)" >&2
    exit 1
fi
if [ ! -d "$PROJ/dnsmasq/src" ]; then
    echo "dnsmasq source missing: $PROJ/dnsmasq" >&2
    exit 1
fi
if [ ! -d "$KERNEL_INC/linux" ]; then
    echo "Linux UAPI headers missing: $KERNEL_INC/linux" >&2
    echo "install linux-libc-dev-$DEB_ARCH-cross (or linux-libc-dev for the host)" >&2
    exit 1
fi

LIBDIR="$SYSROOT/usr/lib/$TRIPLE"
INCDIR="$SYSROOT/usr/include/$TRIPLE"
if [ ! -f "$LIBDIR/libc.a" ] || [ ! -f "$INCDIR/stdio.h" ]; then
    rm -rf "$SYSROOT"
    mkdir -p "$SYSROOT"
    for pkg in "musl_${MUSL_VERSION}_${DEB_ARCH}.deb" \
               "musl-dev_${MUSL_VERSION}_${DEB_ARCH}.deb"; do
        deb="$MUSL_PACKAGE_DIR/$pkg"
        if [ ! -f "$deb" ]; then
            echo "missing musl package: $deb" >&2
            echo "the .deb files are stored in vendor/musl" >&2
            exit 1
        fi
        dpkg-deb -x "$deb" "$SYSROOT"
    done
fi
if [ ! -f "$LIBDIR/libc.a" ] || [ ! -f "$INCDIR/stdio.h" ]; then
    echo "musl sysroot incomplete for $TARGET ($TRIPLE)" >&2
    exit 1
fi

GCCLIB=$("$REALCC" -print-file-name=libgcc.a)
GCCLIBDIR=$(dirname "$GCCLIB")
GCCLIB_EH="$GCCLIBDIR/libgcc_eh.a"
GCCINC=$("$REALCC" -print-file-name=include)
CRT1="$LIBDIR/crt1.o"
CRTI="$LIBDIR/crti.o"
CRTN="$LIBDIR/crtn.o"
CRTBEGIN="$GCCLIBDIR/crtbeginT.o"
CRTEND="$GCCLIBDIR/crtend.o"

for f in "$CRT1" "$CRTI" "$CRTN" "$CRTBEGIN" "$CRTEND" "$GCCLIB" "$GCCLIB_EH" \
         "$LIBDIR/libc.a"; do
    if [ ! -f "$f" ]; then
        echo "toolchain file missing: $f" >&2
        exit 1
    fi
done

cleanup() {
    if [ "${KEEP_WORK:-0}" != 1 ]; then
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT HUP INT TERM

rm -rf "$WORK"
mkdir -p "$WORK"
cp -a "$PROJ/dnsmasq"/. "$WORK"/
rm -rf "$WORK/.git" "$WORK/.gitmodules"
cp "$PROJ/pocketpxe.c" "$PROJ/minihttpd.c" "$WORK"/
python3 "$PROJ/scripts/embed_autoexec.py" \
    "$PROJ/autoexec.ipxe" "$WORK/default_autoexec.h"
make -C "$WORK" clean >/dev/null 2>&1 || true

# A tiny compiler driver: musl headers/libs for compiles, musl CRT + libc
# for links.  The distribution's glibc startup files are never used.
WRAPPER="$WORK/cc-musl-$TARGET"
cat > "$WRAPPER" <<EOF
#!/bin/sh
link=1
for arg in "\$@"; do
    case "\$arg" in
        -c|-S|-E|-M|-MM) link=0 ;;
    esac
done
if [ "\$link" = 0 ]; then
    exec "$REALCC" -nostdinc \\
        -isystem "$INCDIR" -isystem "$GCCINC" \\
        -idirafter "$KERNEL_INC" "\$@"
fi
exec "$REALCC" -nostdinc \\
    -isystem "$INCDIR" -isystem "$GCCINC" \\
    -idirafter "$KERNEL_INC" \\
    -nostdlib -no-pie "$CRT1" "$CRTI" "$CRTBEGIN" "\$@" \\
    -Wl,--start-group "$GCCLIB" "$GCCLIB_EH" "$LIBDIR/libc.a" \\
    -Wl,--end-group "$CRTEND" "$CRTN"
EOF
chmod +x "$WRAPPER"

. "$PROJ/scripts/dnsmasq-flags.sh"

DVER=$("$WORK/bld/get-version" "$WORK" 2>/dev/null || echo 2.93)
case "$DVER" in
    ""|UNKNOWN) DVER=${DNSMASQ_VERSION:-2.93} ;;
esac

COMMON_CFLAGS="-Os -g0 -Wall -Wextra -Wno-unused-parameter \
-fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables \
-fno-unwind-tables -fno-ident -ffunction-sections -fdata-sections \
$ARCH_CFLAGS"
LDFLAGS="-static -no-pie -s -Wl,--gc-sections -Wl,--build-id=none $PAGE_CFLAGS"

# shellcheck disable=SC2086
"$WRAPPER" $COMMON_CFLAGS -I"$WORK" \
    -DIPXE_DNSMASQ_VERSION="\"$DVER\"" -DPOCKETPXE_MUSL=1 \
    -c "$WORK/pocketpxe.c" -o "$WORK/pocketpxe.o"
# shellcheck disable=SC2086
"$WRAPPER" $COMMON_CFLAGS -Dmain=minihttpd_main \
    -c "$WORK/minihttpd.c" -o "$WORK/minihttpd.o"

# shellcheck disable=SC2086
make -C "$WORK" -j"$JOBS" \
    CC="$WRAPPER" \
    CFLAGS="$COMMON_CFLAGS -Dmain=dnsmasq_main" \
    COPTS="$DNSMASQ_COPTS" \
    LDFLAGS="$LDFLAGS" \
    LIBS="$WORK/pocketpxe.o $WORK/minihttpd.o"

mkdir -p "$(dirname "$OUT")"
cp "$WORK/src/dnsmasq" "$OUT"
chmod 755 "$OUT"

echo "built: $OUT ($TARGET, musl $MUSL_VERSION)"
if command -v file >/dev/null 2>&1; then
    file "$OUT"
fi
sha256sum "$OUT"
if command -v readelf >/dev/null 2>&1; then
    if readelf -l "$OUT" 2>/dev/null | grep -q INTERP; then
        echo "ERROR: output has a PT_INTERP segment (not static)" >&2
        exit 1
    fi
    if readelf -d "$OUT" 2>/dev/null | grep -q NEEDED; then
        echo "ERROR: output has DT_NEEDED entries (not static)" >&2
        exit 1
    fi
    echo "static check: OK (no PT_INTERP, no DT_NEEDED)"
fi
