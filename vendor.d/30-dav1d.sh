#!/usr/bin/env bash
# dav1d — AV1 decoder (FFmpeg has no native software AV1 decoding)
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

DAV1D_VERSION=1.6.0
# sha256 matches the publisher's checksum file
DAV1D_SHA256=bf6e056c1260cd0de03bacc41a49c738809750c7c3544ec2629070dc512562b7
# tarball URL, @V@ = DAV1D_VERSION (update-vendor.sh probes with it too)
DAV1D_URL=https://downloads.videolan.org/pub/videolan/dav1d/@V@/dav1d-@V@.tar.xz

built dav1d && exit 0

fetch "${DAV1D_URL//@V@/$DAV1D_VERSION}" dav1d "$DAV1D_SHA256"
echo "==> building dav1d"
(cd "$SRC/dav1d" && \
    meson setup build --prefix="$PREFIX" --libdir=lib \
        --buildtype=release --default-library=static \
        -Denable_tools=false -Denable_tests=false \
        -Dc_args="$SECTION_CFLAGS" && \
    ninja -C build && ninja -C build install)
mark dav1d
