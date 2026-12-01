#!/bin/sh
# Mede se a memória residente é liberada após uma transformação grande bem-sucedida.
# Execução finita; usa nginx plain e um caso conhecido como seguro nesta máquina.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
export NGINX_PREFIX="$ROOT/build/nginx-plain-install"
export NGINX_RUNTIME="$ROOT/build/nginx-release-runtime"
PIDFILE="$NGINX_RUNTIME/logs/nginx.pid"
RUN_LOG="$ROOT/build/nginx-release-run.log"
OUTDIR="$ROOT/build/nginx-memory-measurements"
REPORT="$OUTDIR/memory-release.txt"
ENDPOINT="${NGINX_IMAGE_ENDPOINT:-resize}"
CONTROL="${NGINX_CONTROL_IMAGE:-png_gray1_1024x1024.png}"
LARGE="${NGINX_LARGE_IMAGE:-png_gray1_16384x32768.png}"
LABEL="${NGINX_TEST_LABEL:+-${NGINX_TEST_LABEL}}"
REPORT="$OUTDIR/memory-release-${ENDPOINT}-$(basename "$CONTROL" .png)-$(basename "$LARGE" .png)${LABEL}.txt"

mkdir -p "$OUTDIR"
rm -f "$PIDFILE"
: > "$RUN_LOG"

read_status_fields() {
  awk '
    /^VmHWM:/ { hwm = $2 }
    /^VmRSS:/ { rss = $2 }
    /^VmSize:/ { vmsize = $2 }
    /^Threads:/ { threads = $2 }
    END {
      printf "hwm_kb=%d rss_kb=%d vmsize_kb=%d threads=%d", hwm, rss, vmsize, threads
    }
  ' "/proc/$1/status" 2>/dev/null
}

wait_exit() {
  pid=$1
  i=0
  while [ $i -lt 50 ] && kill -0 "$pid" 2>/dev/null; do
    i=$((i + 1))
    sleep 0.1
  done
}

nohup "$ROOT/scripts/run_nginx_image_filter.sh" > "$RUN_LOG" 2>&1 &
runner_pid=$!

ready=0
i=0
while [ $i -lt 100 ]; do
  if [ -f "$PIDFILE" ] && curl -sS --max-time 1 -o /dev/null \
    "http://127.0.0.1:18080/size/img/$CONTROL" 2>/dev/null; then
    ready=1
    break
  fi
  i=$((i + 1))
  sleep 0.1
done

if [ "$ready" -ne 1 ]; then
  echo "nginx não ficou pronto" >&2
  kill "$runner_pid" 2>/dev/null || true
  exit 1
fi

pid=$(cat "$PIDFILE")
{
  echo "pid=$pid endpoint=$ENDPOINT control=$CONTROL large=$LARGE"
  echo "initial $(read_status_fields "$pid")"

  meta1=$(curl -sS -o /dev/null --max-time 10 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$CONTROL" 2>&1)
  echo "control_before http=$meta1 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  meta2=$(curl -sS -o /dev/null --max-time 20 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$LARGE" 2>&1)
  echo "large_success_immediate http=$meta2 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  sleep 0.5
  echo "large_success_after_500ms $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  sleep 2
  echo "large_success_after_2s $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  meta3=$(curl -sS -o /dev/null --max-time 10 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$CONTROL" 2>&1)
  echo "control_after http=$meta3 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"
} | tee "$REPORT"

kill "$pid" 2>/dev/null || true
wait_exit "$pid"
wait "$runner_pid" 2>/dev/null || true
printf '%s\n' "report=$REPORT"
