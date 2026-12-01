#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$ROOT/build/harness-bins"
mkdir -p "$OUT"

CFLAGS="-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra"
GD_CFLAGS=$(pkg-config --cflags gdlib 2>/dev/null || printf '')
GD_LIBS=$(pkg-config --libs gdlib 2>/dev/null || printf '%s' '-lgd')

cc $CFLAGS $GD_CFLAGS \
  "$ROOT/harness/gd_image_filter_model.c" \
  -o "$OUT/gd_image_filter_model" \
  $GD_LIBS

cc $CFLAGS $GD_CFLAGS \
  "$ROOT/tools/gen_seed_images.c" \
  -o "$OUT/gen_seed_images" \
  $GD_LIBS

printf '%s\n' "built: $OUT/gd_image_filter_model"
printf '%s\n' "built: $OUT/gen_seed_images"
