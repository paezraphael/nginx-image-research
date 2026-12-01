#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
NGX="$ROOT/nginx"
BUILD="$ROOT/build/nginx-plain-objs"
PREFIX="$ROOT/build/nginx-plain-install"

mkdir -p "$BUILD" "$PREFIX"

cd "$NGX"

# Build não instrumentado para medições de memória end-to-end. Mantém objetos e
# prefixo separados do build ASAN/UBSan usado na validação de memory safety.
sh auto/configure \
  --builddir="$BUILD" \
  --prefix="$PREFIX" \
  --with-http_image_filter_module \
  --without-http_rewrite_module \
  --without-http_gzip_module \
  --with-cc-opt='-g -O2'

# Paralelismo limitado para não pressionar o host durante a análise interativa.
make -j4
make install

printf '%s\n' "nginx plain instalado em: $PREFIX"
printf '%s\n' "binário: $PREFIX/sbin/nginx"
