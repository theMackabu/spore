#!/bin/sh
set -eu

src="$1/userland/usr/local/bin/musl"
build=$2
out=$4
archive=$5
mkdir -p "$build"
export CC=aarch64-unknown-linux-musl-gcc
export NIX_DONT_SET_RPATH_aarch64_unknown_linux_musl=1
{
  basename "$archive"
  cksum "$0" "$src/sched.patch"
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
patch -d "$work" -p1 <"$src/sched.patch"
(
  cd "$work"
  ./configure --target=aarch64-unknown-linux-musl --prefix=/usr --disable-static --disable-wrapper \
    CFLAGS="-O2" LDFLAGS="-Wl,-z,max-page-size=4096"
  make -j"${NUM_JOBS:-4}" lib/libc.so
)
aarch64-unknown-linux-musl-strip -o "$out" "$work/lib/libc.so"
mv "$build/stamp.new" "$build/stamp"
