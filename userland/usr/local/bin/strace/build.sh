#!/bin/sh
set -eu

src="$1/userland/usr/local/bin/strace"
build=$2
sdk="$3/userland/prebuilt/strace-sdk"
out=$4
archive=$5
mkdir -p "$build"
export CC=aarch64-unknown-linux-musl-gcc AR=aarch64-unknown-linux-musl-ar
export RANLIB=aarch64-unknown-linux-musl-ranlib STRIP=aarch64-unknown-linux-musl-strip
{
  basename "$archive"
  cat "$sdk.stamp"
  cksum "$0" "$src/exec-tid.patch"
  "$CC" --version | sed -n '1p'
} >"$build/stamp.new"
if [ -f "$out" ] && cmp -s "$build/stamp.new" "$build/stamp"; then
  rm -f "$build/stamp.new"
  exit 0
fi

work="$build/source"
rm -rf "$work"
mkdir -p "$work"
bsdtar -xf "$archive" --strip-components 1 -C "$work"
patch -d "$work" -p1 <"$src/exec-tid.patch"
(
  cd "$work"
  export CFLAGS="-O2 -std=gnu17 -D_LARGEFILE64_SOURCE"
  # The image supplies libdw's transitive dependencies at runtime.
  export NIX_DONT_SET_RPATH_aarch64_unknown_linux_musl=1
  export LDFLAGS="-Wl,--allow-shlib-undefined,-dynamic-linker,/lib/ld-musl-aarch64.so.1,-z,max-page-size=4096"
  ./configure --host=aarch64-unknown-linux-musl --prefix=/usr \
    --disable-dependency-tracking --enable-bundled=yes --enable-mpers=no --disable-gcc-Werror \
    --with-libdw="$sdk/usr" --without-libunwind --without-libiberty --without-libselinux
  make -j"${NUM_JOBS:-4}" -C src noinst_PROGRAMS=
)
"$STRIP" -o "$out" "$work/src/strace"
mv "$build/stamp.new" "$build/stamp"
