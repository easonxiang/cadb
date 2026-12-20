#!/bin/sh
# Build a .deb from a staged libcadb install tree.
# Usage: build-deb.sh <install-prefix> <version> <arch> <output-dir>
#   arch is a Debian architecture: amd64 or arm64.
# The package "cadb" contains the shared/static libraries, headers,
# CMake package, pkg-config files, and the cadb CLI under /usr.
set -eu
prefix=$1; version=$2; arch=$3; outdir=$4
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/usr" "$root/DEBIAN" "$outdir"
chmod 755 "$root" "$root/DEBIAN"
cp -R "$prefix"/. "$root/usr/"
chmod -R a+rX "$root/usr"
# CMake/pkg-config files reference the staging prefix; rewrite to /usr.
grep -rl "$prefix" "$root/usr/lib/cmake" "$root/usr/lib/pkgconfig" 2>/dev/null \
  | while read -r f; do sed -i "s|$prefix|/usr|g" "$f"; done || true
size=$(du -sk "$root/usr" | cut -f1)
cat > "$root/DEBIAN/control" <<EOF
Package: cadb
Version: $version
Section: libs
Priority: optional
Architecture: $arch
Maintainer: Eason Xiang <eason@weenas.com>
Installed-Size: $size
Homepage: https://github.com/weenas/cadb
Description: Lightweight C11 client library for talking directly to adbd
 libcadb connects directly to Android adbd over TCP without a host-side
 adb server: shell v2, SYNC file transfer, APK install, app management,
 TCP streams and port forwarding. Includes headers, CMake/pkg-config
 integration, the optional cadb-pairing module, and the cadb CLI.
EOF
deb="$outdir/cadb_${version}_${arch}.deb"
dpkg-deb --build --root-owner-group "$root" "$deb" >/dev/null
echo "$deb"
