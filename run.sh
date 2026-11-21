#!/bin/bash

# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

set -euo pipefail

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

python3 -m http.server -d ./build-dbg-client/bin -b "$IP_ADDRESS" "$HTTP_PORT" &
pids+=("$!")
python3 ./tools/prefbuff/server.py ./server/data/game.db --host "$IP_ADDRESS" --port "$PREFBUFF_PORT" &
pids+=("$!")
python3 ./tools/prefadmin/server.py ./server/data/game.db --host "$IP_ADDRESS" --port "$PREFADMIN_PORT" --game-server "127.0.0.1:$ADMIN_API_PORT" &
pids+=("$!")
./build-dbg-server/bin/server --threads=1 --admin-port="$ADMIN_API_PORT" "$IP_ADDRESS" "$WS_PORT" ./server/data/game.db "${ssl_opts[@]}" &
pids+=("$!")

wait
