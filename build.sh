#!/bin/bash

# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

set -euo pipefail

USAGE="Usage: $0 [--no-cli] [--no-tests] [Release|Debug|Bench|ASan|TSan|Dev] [host] [ws|wss] [port]"

# Options may appear anywhere; the rest are positional arguments.
WITH_PREF_CLI=1
WITH_TESTS=1
FLAGS=()
ARGS=()
for arg in "$@"; do
    case "$arg" in
        --no-cli) WITH_PREF_CLI=0; FLAGS+=("$arg") ;;
        --no-tests) WITH_TESTS=0; FLAGS+=("$arg") ;;
        -h|--help) echo "$USAGE"; exit 0 ;;
        -*) echo "$USAGE" >&2; exit 1 ;;
        *) ARGS+=("$arg") ;;
    esac
done
set -- "${ARGS[@]}"

BUILD_MODE=${1:-Debug}
WS_HOST=${2:-0.0.0.0}
WS_PROTOCOL=${3:-ws}
WS_PORT=${4:-8080}
BUILD_TYPE=Debug
SERVER_TARGETS=(server)
(( WITH_PREF_CLI )) && SERVER_TARGETS+=(pref-cli)
(( WITH_TESTS )) && SERVER_TARGETS+=(test_server)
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
    Dev)
        for mode in Debug Bench ASan TSan; do
            echo "Building $mode..."
            "$0" "${FLAGS[@]}" "$mode" "$WS_HOST" "$WS_PROTOCOL" "$WS_PORT"
        done
        exit 0
        ;;
    *)
        echo "$USAGE" >&2
        exit 1
        ;;
esac

if [[ "$WS_PROTOCOL" == "wss" ]]; then
    SERVER_OPTIONS+=(-DPREF_SSL=ON)
fi

if [[ ! -e $SERVER_DIR/CMakeCache.txt ]]; then
cmake -S server -B "$SERVER_DIR" --log-level=ERROR -Wno-author -GNinja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" "${SERVER_OPTIONS[@]}"
fi
cmake --build "$SERVER_DIR" --target "${SERVER_TARGETS[@]}"
if [[ ! -e ./server/data/game.db ]]; then
  touch ./server/data/game.db
fi

if [[ -z "$CLIENT_DIR" ]]; then
    exit 0
fi

if [[ ! -e $CLIENT_DIR/CMakeCache.txt ]]; then
    source /etc/profile.d/emscripten.sh
    emcmake cmake -S client -B "$CLIENT_DIR" --log-level=ERROR -Wno-author -GNinja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -Dprotobuf_BUILD_TESTS=OFF -DPLATFORM=Web -DCMAKE_PREF_HOST="$WS_HOST" -DCMAKE_WEBSOCKET_URL="$WS_PROTOCOL://$WS_HOST:$WS_PORT" -DCMAKE_POLICY_VERSION_MINIMUM=3.5
fi
cmake --build "$CLIENT_DIR" --target docopt fmt libprotobuf-lite raylib spdlog
cmake --build "$CLIENT_DIR" --target client
