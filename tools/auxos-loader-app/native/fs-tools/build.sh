#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# build.sh OUT: the file system tools that go into the app, static programs for arm64.
# The app uses no commands of the Android that it runs on. Sources are checked against their sums.
set -e
HERE=$(realpath "$(dirname "$0")")
OUT=$(realpath -m "${1:?folder for the programs}"); WORK=${WORK:-$PWD/fs-tools-build}; CROSS=${CROSS:-aarch64-linux-gnu}; JOBS=${JOBS:-8}
mkdir -p "$OUT" "$WORK/dl" "$WORK/root"; cd "$WORK"
get() { # URL SHA256
	local file=dl/${1##*/}
	[ -f "$file" ] || curl -fL --retry 3 -o "$file.part" "$1" && [ -f "$file" ] || mv "$file.part" "$file"
	echo "$2  $file" | sha256sum -c -
	local name=${1##*/}; name=${name%.tar.*}
	rm -rf "$name"; tar xf "$file"
}
get https://www.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/v1.47.2/e2fsprogs-1.47.2.tar.xz 08242e64ca0e8194d9c1caad49762b19209a06318199b63ce74ae4ef2d74e63c
get https://git.kernel.org/pub/scm/linux/kernel/git/jaegeuk/f2fs-tools.git/snapshot/f2fs-tools-1.16.0.tar.gz 208c7a07e95383fbd7b466b5681590789dcb41f41bf197369c41a95383b57c5e
get https://github.com/exfatprogs/exfatprogs/releases/download/1.2.5/exfatprogs-1.2.5.tar.xz f27160dcc1ddd17c96cd41a6ceef7037adc2796ab5c5633d3d85cf532c3ee2f0
# gnu11: f2fs-tools has a "bool" of its own, a keyword since C23
export CFLAGS="-O2 -std=gnu11 -ffile-prefix-map=$WORK=." PKG_CONFIG_LIBDIR=$WORK/root/lib/pkgconfig PKG_CONFIG_PATH=

(cd e2fsprogs-1.47.2 && ./configure -q --host=$CROSS --prefix="$WORK/root" --disable-nls --disable-fuse2fs --disable-debugfs --disable-imager --disable-defrag --disable-uuidd --without-libarchive LDFLAGS=-static && make -s -j$JOBS libs && make -s -j$JOBS -C misc mke2fs tune2fs && make -s -j$JOBS -C e2fsck e2fsck && make -s -j$JOBS -C resize resize2fs && make -s -C lib/uuid install >/dev/null)
(cd f2fs-tools-1.16.0 && patch -p1 < "$HERE/f2fs-tools-lseek.patch" && patch -p1 < "$HERE/f2fs-tools-resize.patch" && autoreconf -fi >/dev/null 2>&1 && ./configure -q --host=$CROSS --disable-shared --enable-static --without-selinux --without-blkid --without-lzo2 --without-lz4 CPPFLAGS="-I$WORK/root/include" LDFLAGS="-L$WORK/root/lib" && make -s -j$JOBS LDFLAGS="-L$WORK/root/lib -all-static")
(cd exfatprogs-1.2.5 && ./configure -q --host=$CROSS --disable-shared --enable-static && make -s -j$JOBS LDFLAGS=-all-static)
put() { $CROSS-strip -o "$OUT/lib$2.so" "$1"; }
put e2fsprogs-1.47.2/misc/mke2fs mke2fs; put e2fsprogs-1.47.2/e2fsck/e2fsck e2fsck; put e2fsprogs-1.47.2/resize/resize2fs resize2fs
put f2fs-tools-1.16.0/mkfs/mkfs.f2fs mkfs.f2fs; put f2fs-tools-1.16.0/fsck/fsck.f2fs fsck.f2fs
put exfatprogs-1.2.5/mkfs/mkfs.exfat mkfs.exfat
file "$OUT"/lib*.so | cut -c1-150; ls -l "$OUT"
