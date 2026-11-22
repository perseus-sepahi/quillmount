#!/bin/bash
# Fetches (if needed) and builds libntfs-3g and the ntfsprogs tools as static
# arm64 binaries. The FUSE driver is not built: Quillmount supplies its own front end.
#
# The library is linked from the build tree; `make install` is not used because
# libtool's install step cannot cope with spaces in the project path.
set -euo pipefail

VERSION=2022.10.3
SHA256=f20e36ee68074b845e3629e6bced4706ad053804cbaf062fbae60738f854170c
URL="https://tuxera.com/opensource/ntfs-3g_ntfsprogs-${VERSION}.tgz"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/vendor/ntfs-3g"
mkdir -p "$ROOT/vendor" "$ROOT/build"

if [ ! -f "$SRC/configure" ]; then
	TARBALL="$ROOT/build/ntfs-3g-${VERSION}.tgz"
	[ -f "$TARBALL" ] || curl -fsSL -o "$TARBALL" "$URL"
	echo "${SHA256}  ${TARBALL}" | shasum -a 256 -c - >/dev/null \
		|| { echo "checksum mismatch for $TARBALL" >&2; exit 1; }
	rm -rf "$SRC"
	tar -xzf "$TARBALL" -C "$ROOT/vendor"
	mv "$ROOT/vendor/ntfs-3g_ntfsprogs-${VERSION}" "$SRC"
fi

cd "$SRC"
if [ ! -f config.h ]; then
	./configure --disable-ntfs-3g --disable-shared --enable-static \
		--disable-ldconfig --disable-mtab --disable-plugins \
		CFLAGS="-O2 -g -arch arm64 -mmacosx-version-min=13.0 -Wno-implicit-function-declaration" \
		LDFLAGS="-arch arm64 -mmacosx-version-min=13.0" > "$ROOT/build/vendor-configure.log" 2>&1
fi
make -j"$(sysctl -n hw.ncpu)" > "$ROOT/build/vendor-make.log" 2>&1
ls -l "$SRC/libntfs-3g/.libs/libntfs-3g.a" "$SRC/ntfsprogs/mkntfs" "$SRC/ntfsprogs/ntfsfix"
