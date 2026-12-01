#!/bin/sh
# Testa se um worker nginx sobrevive a uma falha de alocação da libgd e se a
# memória residente é liberada. Execução finita; usa nginx plain e RLIMIT_AS.
#
# Uso:
#   NGINX_RLIMIT_AS_BYTES=805306368 scripts/test_alloc_failure_survival.sh

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
export NGINX_PREFIX="$ROOT/build/nginx-plain-install"
export NGINX_RUNTIME="$ROOT/build/nginx-survival-runtime"
PIDFILE="$NGINX_RUNTIME/logs/nginx.pid"
RUN_LOG="$ROOT/build/nginx-survival-run.log"
OUTDIR="$ROOT/build/nginx-memory-measurements"
LIMIT="${NGINX_RLIMIT_AS_BYTES:-805306368}"
ENDPOINT="${NGINX_IMAGE_ENDPOINT:-resize}"
CONTROL="${NGINX_CONTROL_IMAGE:-png_rgb_1024x1024.png}"
LARGE="${NGINX_LARGE_IMAGE:-png_gray1_32768x65535.png}"
REPORT="$OUTDIR/alloc-failure-survival-${ENDPOINT}-${LIMIT}.txt"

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

nohup prlimit --as="$LIMIT" "$ROOT/scripts/run_nginx_image_filter.sh" > "$RUN_LOG" 2>&1 &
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
  echo "pid=$pid rlimit_as_bytes=$LIMIT endpoint=$ENDPOINT control=$CONTROL large=$LARGE"
  echo "initial $(read_status_fields "$pid")"

  meta1=$(curl -sS -o /dev/null --max-time 10 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$CONTROL" 2>&1)
  echo "control_before http=$meta1 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  meta2=$(curl -sS -o /dev/null --max-time 20 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$LARGE" 2>&1)
  echo "large_alloc_failure http=$meta2 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  sleep 0.2
  echo "after_gc_pause $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"

  meta3=$(curl -sS -o /dev/null --max-time 10 -w '%{http_code}' \
    "http://127.0.0.1:18080/$ENDPOINT/img/$CONTROL" 2>&1)
  echo "control_after http=$meta3 $(read_status_fields "$pid") alive=$(kill -0 "$pid" 2>/dev/null && echo yes || echo no)"
} | tee "$REPORT"

kill "$pid" 2>/dev/null || true
wait_exit "$pid"
wait "$runner_pid" 2>/dev/null || true
printf '%s\n' "report=$REPORT"
