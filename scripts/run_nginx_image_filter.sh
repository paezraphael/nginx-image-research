#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
PREFIX="${NGINX_PREFIX:-$ROOT/build/nginx-install}"
RUNTIME="${NGINX_RUNTIME:-$ROOT/build/nginx-runtime}"
WEBROOT="$RUNTIME/webroot"
LOGS="$RUNTIME/logs"
NGINX="$PREFIX/sbin/nginx"
RESIZE_WIDTH="${NGINX_RESIZE_WIDTH:-128}"
RESIZE_HEIGHT="${NGINX_RESIZE_HEIGHT:-128}"

if [ ! -x "$NGINX" ]; then
  printf '%s\n' "nginx não encontrado; rode scripts/build_nginx_asan.sh primeiro" >&2
  exit 1
fi

mkdir -p \
  "$WEBROOT/resize/img" \
  "$WEBROOT/crop/img" \
  "$WEBROOT/rotate/img" \
  "$WEBROOT/size/img" \
  "$LOGS" \
  "$RUNTIME/client_body_temp" \
  "$RUNTIME/proxy_temp" \
  "$RUNTIME/fastcgi_temp" \
  "$RUNTIME/uwsgi_temp" \
  "$RUNTIME/scgi_temp"

# Publica as mesmas imagens nos três endpoints. Não remove arquivos antigos;
# apenas atualiza os seeds atuais.
for seeddir in "$ROOT/seeds" "$ROOT/seeds-dimension"; do
  if [ -d "$seeddir" ]; then
    find "$seeddir" -maxdepth 1 -type f | while IFS= read -r file; do
      base=${file##*/}
      cp "$file" "$WEBROOT/resize/img/$base"
      cp "$file" "$WEBROOT/crop/img/$base"
      cp "$file" "$WEBROOT/rotate/img/$base"
      cp "$file" "$WEBROOT/size/img/$base"
    done
  fi
done

cat > "$RUNTIME/nginx.conf" <<EOF
worker_processes 1;
daemon off;
master_process off;
error_log $LOGS/error.log info;
pid $LOGS/nginx.pid;

events {
    worker_connections 128;
}

http {
    include $PREFIX/conf/mime.types;
    default_type application/octet-stream;
    access_log $LOGS/access.log;

    client_body_temp_path $RUNTIME/client_body_temp;
    proxy_temp_path $RUNTIME/proxy_temp;
    fastcgi_temp_path $RUNTIME/fastcgi_temp;
    uwsgi_temp_path $RUNTIME/uwsgi_temp;
    scgi_temp_path $RUNTIME/scgi_temp;

    server {
        listen 127.0.0.1:18080;
        server_name localhost;
        root $WEBROOT;

        location /resize/img/ {
            image_filter resize $RESIZE_WIDTH $RESIZE_HEIGHT;
            image_filter_buffer 8m;
            image_filter_sharpen 5;
        }

        location /crop/img/ {
            image_filter crop 96 96;
            image_filter_buffer 8m;
            image_filter_sharpen 5;
        }

        location /rotate/img/ {
            image_filter rotate 90;
            image_filter_buffer 8m;
        }

        location /size/img/ {
            image_filter size;
            image_filter_buffer 8m;
        }
    }
}
EOF

export ASAN_OPTIONS="${ASAN_OPTIONS:-abort_on_error=1:print_stacktrace=1:detect_leaks=0}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

printf '%s\n' "nginx image_filter em http://127.0.0.1:18080/"
printf '%s\n' "exemplos: /resize/img/tc_gradient_257x193.png /crop/img/pal_transparent_64x64.gif /rotate/img/tc_odd_31x17.webp"
exec "$NGINX" -p "$RUNTIME" -c "$RUNTIME/nginx.conf"
