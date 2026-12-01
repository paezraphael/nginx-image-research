#!/bin/sh
# Mede pico de memória end-to-end do nginx plain usando VmHWM.
# Cada caso executa em um nginx recém-iniciado para evitar contaminação.
#
# Uso:
#   scripts/measure_nginx_memory.sh png_rgb_1024x1024.png [outro.png ...]

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
export NGINX_PREFIX="$ROOT/build/nginx-plain-install"
export NGINX_RUNTIME="$ROOT/build/nginx-plain-runtime"
PIDFILE="$NGINX_RUNTIME/logs/nginx.pid"
RUN_LOG="$ROOT/build/nginx-plain-runtime.log"
OUTDIR="$ROOT/build/nginx-memory-measurements"
REPORT="$OUTDIR/report.csv"

if [ ! -x "$NGINX_PREFIX/sbin/nginx" ]; then
  echo "nginx plain não encontrado; rode scripts/build_nginx_plain.sh primeiro" >&2
  exit 1
fi

if [ $# -eq 0 ]; then
  set -- png_rgb_1024x1024.png png_rgb_8192x8192.png
fi

mkdir -p "$OUTDIR"
RLIMIT_AS_BYTES="${NGINX_RLIMIT_AS_BYTES:-0}"
ENDPOINT="${NGINX_IMAGE_ENDPOINT:-resize}"
printf '%s\n' 'file,input_bytes,rlimit_as_bytes,http,bytes_out,curl_rc,time_total,baseline_hwm_kb,peak_hwm_kb,delta_hwm_kb,output' > "$REPORT"

read_hwm_kb() {
  awk '/^VmHWM:/ { print $2; found=1 } END { if (!found) print 0 }' "/proc/$1/status" 2>/dev/null || printf '0\n'
}

wait_process_exit() {
  pid=$1
  i=0
  while [ $i -lt 50 ] && kill -0 "$pid" 2>/dev/null; do
    i=$((i + 1))
    sleep 0.1
  done
}

measure_one() {
  file=$1
  input="$ROOT/seeds-dimension/$file"
  output="$OUTDIR/out_${file}"
  curl_meta="$OUTDIR/curl_${file}.meta"

  if [ ! -f "$input" ]; then
    echo "input ausente: $input" >&2
    return 1
  fi

  rm -f "$PIDFILE" "$curl_meta" "$output"
  : > "$RUN_LOG"
  if [ "$RLIMIT_AS_BYTES" != 0 ]; then
    nohup prlimit --as="$RLIMIT_AS_BYTES" "$ROOT/scripts/run_nginx_image_filter.sh" > "$RUN_LOG" 2>&1 &
  else
    nohup "$ROOT/scripts/run_nginx_image_filter.sh" > "$RUN_LOG" 2>&1 &
  fi
  runner_pid=$!

  ready=0
  i=0
  while [ $i -lt 100 ]; do
    if [ -f "$PIDFILE" ] && curl -sS --max-time 1 -o /dev/null \
      'http://127.0.0.1:18080/size/img/png_rgb_1024x1024.png' 2>/dev/null; then
      ready=1
      break
    fi
    i=$((i + 1))
    sleep 0.1
  done

  if [ "$ready" -ne 1 ] || [ ! -f "$PIDFILE" ]; then
    echo "nginx plain não ficou pronto para $file" >&2
    kill "$runner_pid" 2>/dev/null || true
    return 1
  fi

  nginx_pid=$(cat "$PIDFILE" 2>/dev/null || printf '')
  baseline=$(read_hwm_kb "$nginx_pid")
  input_bytes=$(wc -c < "$input" | tr -d ' ')

  timeout 30 curl -sS -o "$output" \
    -w 'http=%{http_code} bytes=%{size_download} time=%{time_total}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$file" > "$curl_meta" 2>&1
  curl_rc=$?

  peak=$(read_hwm_kb "$nginx_pid")
  delta=$((peak - baseline))

  http=$(sed -n 's/.*http=\([0-9][0-9]*\).*/\1/p' "$curl_meta" | tail -1)
  bytes_out=$(sed -n 's/.*bytes=\([0-9][0-9]*\).*/\1/p' "$curl_meta" | tail -1)
  time_total=$(sed -n 's/.*time=\([0-9.][0-9.]*\).*/\1/p' "$curl_meta" | tail -1)
  : "${http:=0}"
  : "${bytes_out:=0}"
  : "${time_total:=0}"

  printf '%s\n' "$file,$input_bytes,$RLIMIT_AS_BYTES,$http,$bytes_out,$curl_rc,$time_total,$baseline,$peak,$delta,$output" >> "$REPORT"

  kill "$nginx_pid" 2>/dev/null || true
  wait_process_exit "$nginx_pid"
  wait "$runner_pid" 2>/dev/null || true
}

for file do
  measure_one "$file"
done

printf '%s\n' "report=$REPORT"
cat "$REPORT"
