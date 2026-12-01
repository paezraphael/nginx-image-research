#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$ROOT/build/harness-bins"
mkdir -p "$OUT"

CFLAGS="-g -O2 -Wall -Wextra"
GD_CFLAGS=$(pkg-config --cflags gdlib 2>/dev/null || printf '')
GD_LIBS=$(pkg-config --libs gdlib 2>/dev/null || printf '%s' '-lgd')

cc $CFLAGS $GD_CFLAGS \
  "$ROOT/harness/gd_image_filter_model.c" \
  -o "$OUT/gd_image_filter_model_plain" \
  $GD_LIBS

cc $CFLAGS $GD_CFLAGS \
  "$ROOT/harness/gd_memory_sequence.c" \
  -o "$OUT/gd_memory_sequence" \
  $GD_LIBS

cc $CFLAGS \
  "$ROOT/harness/malloc_order_model.c" \
  -o "$OUT/malloc_order_model"

cc $CFLAGS \
  "$ROOT/harness/malloc_dst_rows_model.c" \
  -o "$OUT/malloc_dst_rows_model"

cc $CFLAGS -shared -fPIC \
  "$ROOT/harness/malloc_trace.c" \
  -o "$OUT/malloc_trace.so" \
  -ldl

cc $CFLAGS -shared -fPIC \
  "$ROOT/harness/malloc_shift.c" \
  -o "$OUT/malloc_shift.so" \
  -ldl

printf '%s\n' "built: $OUT/gd_image_filter_model_plain"
printf '%s\n' "built: $OUT/gd_memory_sequence"
printf '%s\n' "built: $OUT/malloc_order_model"
printf '%s\n' "built: $OUT/malloc_dst_rows_model"
printf '%s\n' "built: $OUT/malloc_trace.so"
