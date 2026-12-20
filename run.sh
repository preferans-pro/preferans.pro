#!/bin/bash

# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

set -euo pipefail

usage() {
  cat <<EOF
Usage: $0 [--no-pref-server] [--no-http-server] [--no-prefbuff] [--no-prefadmin] [--no-prefnotify]
          [ip] [http-port] [ws-port] [prefbuff-port] [admin-api-port] [prefadmin-port] [cert key dh]

Runs the game server, the HTTP server of the client, Prefbuff, Prefadmin and Prefnotify (--dry-run);
the --no-* options leave the named services out.
EOF
}

run_pref_server=1
run_http_server=1
run_prefbuff=1
run_prefadmin=1
run_prefnotify=1
args=()
for arg in "$@"; do
  case "$arg" in
    --no-pref-server) run_pref_server=0 ;;
    --no-http-server) run_http_server=0 ;;
    --no-prefbuff) run_prefbuff=0 ;;
    --no-prefadmin) run_prefadmin=0 ;;
    --no-prefnotify) run_prefnotify=0 ;;
    -h|--help) usage; exit 0 ;;
    -*) echo "Unknown option: $arg" >&2; usage >&2; exit 1 ;;
    *) args+=("$arg") ;;
  esac
done
set -- "${args[@]+"${args[@]}"}"

if (( run_pref_server + run_http_server + run_prefbuff + run_prefadmin + run_prefnotify == 0 )); then
  echo "Nothing to run" >&2
  exit 1
fi

IP_ADDRESS=${1:-0.0.0.0}
HTTP_PORT=${2:-8000}
WS_PORT=${3:-8080}
PREFBUFF_PORT=${4:-8081}
ADMIN_API_PORT=${5:-9090}
PREFADMIN_PORT=${6:-9091}
CERT=${7:-}
KEY=${8:-}
DH=${9:-}

ssl_opts=()
if [ -n "$CERT" ]; then
  ssl_opts+=( "--cert=${CERT}" )
fi
if [ -n "$KEY" ]; then
  ssl_opts+=( "--key=${KEY}" )
fi
if [ -n "$DH" ]; then
  ssl_opts+=( "--dh=${DH}" )
fi

pids=()
cleanup() {
  if (( ${#pids[@]} > 0 )); then
    kill -TERM "${pids[@]}" 2>/dev/null || true
    wait "${pids[@]}" 2>/dev/null || true
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if (( run_http_server )); then
  python3 ./tools/prefhttp.py ./build-dbg-client/bin --host "$IP_ADDRESS" --port "$HTTP_PORT" &
  pids+=("$!")
fi
if (( run_prefbuff )); then
  python3 ./tools/prefbuff/server.py ./server/data/game.db --host "$IP_ADDRESS" --port "$PREFBUFF_PORT" \
    --game-port "$HTTP_PORT" --prefadmin-port "$PREFADMIN_PORT" &
  pids+=("$!")
fi
if (( run_prefadmin )); then
  python3 ./tools/prefadmin/server.py ./server/data/game.db --host "$IP_ADDRESS" --port "$PREFADMIN_PORT" \
    --game-server "127.0.0.1:$ADMIN_API_PORT" --game-port "$HTTP_PORT" --prefbuff-port "$PREFBUFF_PORT" &
  pids+=("$!")
fi
if (( run_prefnotify )); then
  python3 ./tools/prefnotify.py ./server/data/game.db --dry-run &
  pids+=("$!")
fi
if (( run_pref_server )); then
  ./build-dbg-server/bin/server --threads=1 --admin-port="$ADMIN_API_PORT" "$IP_ADDRESS" "$WS_PORT" ./server/data/game.db "${ssl_opts[@]+"${ssl_opts[@]}"}" &
  pids+=("$!")
fi

wait
