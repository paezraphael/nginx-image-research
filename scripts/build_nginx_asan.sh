#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
NGX="$ROOT/nginx"
BUILD="$ROOT/build/nginx-objs"
PREFIX="$ROOT/build/nginx-install"

mkdir -p "$BUILD" "$PREFIX"

cd "$NGX"

# auto/configure é o configurador real no mirror git do nginx; o wrapper
# ./configure presente nos tarballs oficiais não existe nesse checkout.
sh auto/configure \
  --builddir="$BUILD" \
  --prefix="$PREFIX" \
  --with-http_image_filter_module \
  --without-http_rewrite_module \
  --without-http_gzip_module \
  --with-cc-opt='-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer' \
  --with-ld-opt='-fsanitize=address,undefined'

make -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || printf '2')"
make install

printf '%s\n' "nginx ASAN instalado em: $PREFIX"
printf '%s\n' "binário: $PREFIX/sbin/nginx"
