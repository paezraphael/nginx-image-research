#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN="$ROOT/build/harness-bins/gd_image_filter_model"

if [ ! -x "$BIN" ]; then
  printf '%s\n' "harness não encontrado; rode scripts/build_harness.sh" >&2
  exit 1
fi

if [ "$#" -lt 1 ]; then
  printf '%s\n' "Uso: $0 <imagem|diretório> [mais...]" >&2
  exit 1
fi

run_one() {
  file=$1
  printf '\n===== %s =====\n' "$file"
  for mode in resize crop rotate; do
    case $mode in
      rotate) args="rotate 128 128 90 5 1" ;;
      crop) args="crop 96 96 0 5 1" ;;
      *) args="resize 128 128 0 5 1" ;;
    esac
    printf '%s\n' "--- $args"
    timeout 10 env \
      ASAN_OPTIONS='abort_on_error=0:print_stacktrace=1:detect_leaks=0' \
      UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=0' \
      "$BIN" "$file" $args 2>&1 | sed -n '1,80p'
    printf 'rc=%s\n' "$?"
  done
}

for item in "$@"; do
  if [ -d "$item" ]; then
    find "$item" -maxdepth 1 -type f | sort | while IFS= read -r file; do
      run_one "$file"
    done
  else
    run_one "$item"
  fi
done
