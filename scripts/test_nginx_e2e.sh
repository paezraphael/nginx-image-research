#!/bin/sh
# test_nginx_e2e.sh — executa testes end-to-end finitos contra o nginx ASAN.
#
# Uso:
#   scripts/test_nginx_e2e.sh          # smoke test pequeno
#   scripts/test_nginx_e2e.sh full     # todos os seeds locais
#   scripts/test_nginx_e2e.sh gif      # corpus GIF adversarial do gd-freetype-research
#   scripts/test_nginx_e2e.sh pngdim   # valida parsing/bypass em PNGs com dimensões >16 bits
#
# O script não fica em foreground. Se precisar iniciar o nginx, inicia em
# background e encerra ao final. Se já houver um nginx rodando nesse runtime,
# reutiliza e não o encerra.

set -u

MODE=${1:-smoke}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
PREFIX="$ROOT/build/nginx-install"
RUNTIME="$ROOT/build/nginx-runtime"
LOGS="$RUNTIME/logs"
NGINX="$PREFIX/sbin/nginx"
PIDFILE="$LOGS/nginx.pid"
RESULTS="$ROOT/build/e2e-results"
REPORT="$ROOT/build/e2e-report.txt"
STARTED=0
NGINX_PID=''

if [ ! -x "$NGINX" ]; then
  echo "nginx não encontrado; rode scripts/build_nginx_asan.sh primeiro" >&2
  exit 1
fi

mkdir -p "$RESULTS" "$LOGS"
: > "$REPORT"

log() {
  printf '%s\n' "$*" | tee -a "$REPORT"
}

pid_running() {
  [ -n "$1" ] && kill -0 "$1" 2>/dev/null
}

if [ -f "$PIDFILE" ]; then
  NGINX_PID=$(cat "$PIDFILE" 2>/dev/null || printf '')
fi

if pid_running "$NGINX_PID"; then
  log "nginx: reutilizando processo existente pid=$NGINX_PID"
else
  log "nginx: iniciando em background"
  nohup "$ROOT/scripts/run_nginx_image_filter.sh" > "$ROOT/build/nginx-runtime.log" 2>&1 &
  STARTED=1

  i=0
  ready=0
  while [ $i -lt 100 ]; do
    if curl -sS --max-time 1 -o /dev/null 'http://127.0.0.1:18080/resize/img/tc_small_16x16.png' 2>/dev/null; then
      ready=1
      break
    fi
    i=$((i + 1))
    sleep 0.1
  done

  if [ "$ready" -ne 1 ]; then
    log 'ERROR: nginx não respondeu em 10s'
    exit 1
  fi

  if [ -f "$PIDFILE" ]; then
    NGINX_PID=$(cat "$PIDFILE" 2>/dev/null || printf '')
  fi
  log "nginx: pronto pid=${NGINX_PID:-desconhecido}"
fi

run_request() {
  mode=$1
  file=$2
  out="$RESULTS/${mode}_${file}"
  line=$(timeout 10 curl -sS -o "$out" \
    -w 'http=%{http_code} bytes=%{size_download} type=%{content_type} time=%{time_total}' \
    "http://127.0.0.1:18080/$mode/img/$file" 2>&1)
  rc=$?
  log "$mode/$file rc=$rc $line"
}

run_case() {
  file=$1
  run_request resize "$file"
  run_request crop "$file"
  run_request rotate "$file"
}

png_size_json_dims() {
  python3 - "$1" <<'PY'
import json
import sys

try:
    with open(sys.argv[1], 'rb') as fp:
        data = json.load(fp)
    img = data.get('img') or {}
    print(f"{img.get('width')}x{img.get('height')}")
except Exception:
    print('invalid')
PY
}

run_pngdim_case() {
  file=$1
  real_dims=$2
  expected_low16_dims=$3

  size_out="$RESULTS/size_${file}.json"
  line=$(timeout 10 curl -sS -o "$size_out" \
    -w 'http=%{http_code} bytes=%{size_download} type=%{content_type} time=%{time_total}' \
    "http://127.0.0.1:18080/size/img/$file" 2>&1)
  rc=$?
  parsed_dims=$(png_size_json_dims "$size_out")
  body=$(tr '\n' ' ' < "$size_out" 2>/dev/null || printf '')
  log "size/$file rc=$rc $line real=$real_dims parsed=$parsed_dims expected_low16=$expected_low16_dims body=$body"
  if [ "$parsed_dims" = "$expected_low16_dims" ]; then
    log "size/$file parser_low16=confirmed"
  else
    log "size/$file parser_low16=unexpected"
  fi

  resize_out="$RESULTS/resize_${file}"
  line=$(timeout 20 curl -sS -o "$resize_out" \
    -w 'http=%{http_code} bytes=%{size_download} type=%{content_type} time=%{time_total}' \
    "http://127.0.0.1:18080/resize/img/$file" 2>&1)
  rc=$?
  in_sha=$(sha256sum "$ROOT/seeds-dimension/$file" 2>/dev/null | awk '{print $1}')
  out_sha=$(sha256sum "$resize_out" 2>/dev/null | awk '{print $1}')
  in_desc=$(file -b "$ROOT/seeds-dimension/$file" 2>/dev/null || printf 'indisponível')
  out_desc=$(file -b "$resize_out" 2>/dev/null || printf 'indisponível')

  if [ -n "$in_sha" ] && [ "$in_sha" = "$out_sha" ]; then
    behavior=asis-identical
  else
    behavior=transformed-or-error
  fi

  log "resize/$file rc=$rc $line behavior=$behavior"
  log "resize/$file input: $in_desc"
  log "resize/$file output: $out_desc"
}

log "mode=$MODE"
log '--- requests ---'

case $MODE in
  smoke)
    run_request resize tc_gradient_257x193.png
    run_request resize tc_large_2048x1536.webp
    run_request crop pal_transparent_64x64.gif
    run_request crop tc_wide_1024x2.png
    run_request rotate tc_odd_31x17.webp
    run_request rotate pal_even_32x18.gif
    ;;
  full)
    find "$ROOT/seeds" -maxdepth 1 -type f -printf '%f\n' | sort | while IFS= read -r file; do
      run_case "$file"
    done
    ;;
  gif)
    GIFCORPUS="$ROOT/../gd-freetype-research/fuzzing/corpus/gif-targeted"
    if [ ! -d "$GIFCORPUS" ]; then
      log "ERROR: corpus GIF não encontrado: $GIFCORPUS"
      exit 1
    fi
    mkdir -p "$RUNTIME/webroot/resize/img" "$RUNTIME/webroot/crop/img" "$RUNTIME/webroot/rotate/img"
    find "$GIFCORPUS" -maxdepth 1 -type f -name '*.gif' | while IFS= read -r src; do
      base=${src##*/}
      cp "$src" "$RUNTIME/webroot/resize/img/$base"
      cp "$src" "$RUNTIME/webroot/crop/img/$base"
      cp "$src" "$RUNTIME/webroot/rotate/img/$base"
      run_case "$base"
    done
    ;;
  pngdim)
    if [ ! -d "$ROOT/seeds-dimension" ]; then
      log 'ERROR: seeds-dimension ausente; rode tools/gen_png_dimension_cases.py'
      exit 1
    fi
    mkdir -p "$RUNTIME/webroot/size/img"
    find "$ROOT/seeds-dimension" -maxdepth 1 -type f -name '*.png' | while IFS= read -r src; do
      base=${src##*/}
      cp "$src" "$RUNTIME/webroot/resize/img/$base"
      cp "$src" "$RUNTIME/webroot/size/img/$base"
    done

    # Dimensões reais e dimensões esperadas se apenas os 16 bits baixos forem lidos.
    run_pngdim_case png_rgb_65536x64.png 65536x64 0x64
    run_pngdim_case png_rgb_65600x64.png 65600x64 64x64
    run_pngdim_case png_rgb_65664x64.png 65664x64 128x64
    run_pngdim_case png_rgb_65665x64.png 65665x64 129x64
    run_pngdim_case png_rgb_64x65536.png 64x65536 64x0
    run_pngdim_case png_rgb_64x65600.png 64x65600 64x64
    run_pngdim_case png_rgb_64x65664.png 64x65664 64x128
    run_pngdim_case png_rgb_64x65665.png 64x65665 64x129
    ;;
  *)
    echo "Uso: $0 [smoke|full|gif|pngdim]" >&2
    exit 1
    ;;
esac

log '--- output files ---'
for file in "$RESULTS"/*; do
  [ -f "$file" ] || continue
  desc=$(file -b "$file" 2>/dev/null || printf 'file indisponível')
  log "${file##*/}: $desc"
done

log '--- sanitizer/crash scan ---'
SANHITS=$(grep -h -n -E 'AddressSanitizer|UndefinedBehaviorSanitizer|runtime error|SEGV|heap-|stack-|global-|worker process.* exited|signal' \
  "$LOGS/error.log" "$ROOT/build/nginx-runtime.log" 2>/dev/null || true)
if [ -n "$SANHITS" ]; then
  printf '%s\n' "$SANHITS" | tee -a "$REPORT"
else
  log 'nenhum hit ASAN/UBSan/crash encontrado'
fi

log '--- access summary ---'
if [ -f "$LOGS/access.log" ]; then
  total=$(wc -l < "$LOGS/access.log" 2>/dev/null || printf '0')
  log "access_lines=$total"
  tail -20 "$LOGS/access.log" 2>/dev/null | tee -a "$REPORT" >/dev/null
else
  log 'access.log ausente'
fi

if [ "$STARTED" -eq 1 ] && pid_running "$NGINX_PID"; then
  log "nginx: encerrando processo iniciado pelo teste pid=$NGINX_PID"
  kill "$NGINX_PID" 2>/dev/null || true
  i=0
  while [ $i -lt 30 ] && pid_running "$NGINX_PID"; do
    i=$((i + 1))
    sleep 0.1
  done
fi

log "report=$REPORT"
cat "$REPORT"
