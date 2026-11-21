#!/bin/bash -x

# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

set -euo pipefail

BUILD_MODE=${1:-Debug}
WS_HOST=${2:-0.0.0.0}
WS_PROTOCOL=${3:-ws}
WS_PORT=${4:-8080}
BUILD_TYPE=Debug
SERVER_TARGETS=(server pref-cli test_server)
SERVER_OPTIONS=()
CLIENT_DIR=""

case "$BUILD_MODE" in
    Release)
        BUILD_TYPE=Release
        SERVER_DIR="build-server"
        CLIENT_DIR="build-client"
        SERVER_TARGETS=(server)
        ;;
    Debug)
        SERVER_DIR="build-dbg-server"
        CLIENT_DIR="build-dbg-client"
        ;;
    Bench)
        BUILD_TYPE=RelWithDebInfo
        SERVER_DIR="build-bench-server"
        ;;
    ASan)
        SERVER_DIR="build-asan-server"
        SERVER_OPTIONS=(-DENABLE_SANITIZERS=ON)
        ;;
    TSan)
        SERVER_DIR="build-tsan-server"
        SERVER_OPTIONS=(-DENABLE_THREAD_SANITIZER=ON)
        ;;
    *)
        echo "Usage: $0 [Release|Debug|Bench|ASan|TSan] [host] [ws|wss] [port]" >&2
        exit 1
        ;;
esac

if [[ "$WS_PROTOCOL" == "wss" ]]; then
    SERVER_OPTIONS+=(-DPREF_SSL=ON)
fi

cmake -S server -B "$SERVER_DIR" -GNinja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" "${SERVER_OPTIONS[@]}"
cmake --build "$SERVER_DIR" --target "${SERVER_TARGETS[@]}"
if [[ ! -e ./server/data/game.db ]]; then
  touch ./server/data/game.db
fi

if [[ -z "$CLIENT_DIR" ]]; then
    exit 0
fi

source /etc/profile.d/emscripten.sh
emcmake cmake -S client -B "$CLIENT_DIR" -G "Unix Makefiles" -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -Dprotobuf_BUILD_TESTS=OFF -DPLATFORM=Web -DCMAKE_PREF_HOST="$WS_HOST" -DCMAKE_WEBSOCKET_URL="$WS_PROTOCOL://$WS_HOST:$WS_PORT" -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build "$CLIENT_DIR" -j "$(nproc)" --target docopt fmt libprotobuf-lite raylib spdlog
cmake --build "$CLIENT_DIR" -j "$(nproc)" --target client
