#!/bin/bash

# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

set -euo pipefail

USAGE="Usage: $0 [--dynamic] [--no-cli] [--no-tests] [Release|Debug|Bench|ASan|TSan|Dev] [host] [ws|wss] [port]"

# Options may appear anywhere; the rest are positional arguments.
WITH_PREF_CLI=1
WITH_TESTS=1
STATIC=1
FLAGS=()
ARGS=()
for arg in "$@"; do
    case "$arg" in
        --no-cli) WITH_PREF_CLI=0; FLAGS+=("$arg") ;;
        --no-tests) WITH_TESTS=0; FLAGS+=("$arg") ;;
        --dynamic) STATIC=0; FLAGS+=("$arg") ;;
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
        if (( WITH_PREF_CLI )); then SERVER_TARGETS+=(pref-cli); fi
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
        STATIC=0
        SERVER_DIR="build-asan-server"
        SERVER_OPTIONS=(-DENABLE_SANITIZERS=ON)
        ;;
    TSan)
        STATIC=0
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

if [[ "$WS_PROTOCOL" != "ws" && "$WS_PROTOCOL" != "wss" ]]; then
    echo "$USAGE" >&2
    exit 1
fi

SSL=OFF
[[ "$WS_PROTOCOL" == "wss" ]] && SSL=ON
STATIC_OPTION=OFF
STATIC_PREFIX=""
if (( STATIC )); then
    STATIC_PREFIX=$("$(dirname "$0")/scripts/static-deps.sh" "$WS_PROTOCOL")
    STATIC_OPTION=ON
    SERVER_OPTIONS+=("-DCMAKE_PREFIX_PATH=$STATIC_PREFIX")
fi
SERVER_OPTIONS+=("-DPREF_STATIC=$STATIC_OPTION" "-DPREF_SSL=$SSL")

# Invalidate cached package paths and options on a linkage, TLS, or prefix change.
SERVER_ID=$(printf '%s\n' "$BUILD_TYPE" "$STATIC_OPTION" "$SSL" "$STATIC_PREFIX" \
    "${SERVER_OPTIONS[@]}" "${CMAKE_PREFIX_PATH:-}" | sha256sum | cut -d' ' -f1)
SERVER_STAMP="$SERVER_DIR/.build-sh-config"
if [[ ! -f $SERVER_DIR/CMakeCache.txt || ! -f $SERVER_STAMP ]] || [[ $(cat "$SERVER_STAMP") != "$SERVER_ID" ]]; then
    mkdir -p "$SERVER_DIR"
    rm -f -- "$SERVER_STAMP"
    cmake --fresh -S server -B "$SERVER_DIR" --log-level=ERROR -Wno-author -GNinja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" "${SERVER_OPTIONS[@]}"
    printf '%s\n' "$SERVER_ID" > "$SERVER_STAMP"
fi
cmake --build "$SERVER_DIR" --target "${SERVER_TARGETS[@]}"
if [[ ! -e ./server/data/game.db ]]; then
  touch ./server/data/game.db
fi

if [[ -z "$CLIENT_DIR" ]]; then
    exit 0
fi

CLIENT_CACHE="$CLIENT_DIR/CMakeCache.txt"
CLIENT_URL="$WS_PROTOCOL://$WS_HOST:$WS_PORT"
if [[ ! -f $CLIENT_CACHE ]] || \
   ! grep -Fxq "CMAKE_WEBSOCKET_URL:UNINITIALIZED=$CLIENT_URL" "$CLIENT_CACHE" || \
   { [[ "$WS_PROTOCOL" == "wss" ]] && ! grep -Fxq "CMAKE_PREF_HOST:UNINITIALIZED=$WS_HOST" "$CLIENT_CACHE"; } || \
   { [[ "$WS_PROTOCOL" == "ws" ]] && grep -q '^CMAKE_PREF_HOST:' "$CLIENT_CACHE"; }; then
    source /etc/profile.d/emscripten.sh
    CLIENT_GENERATOR=()
    [[ -f $CLIENT_CACHE ]] || CLIENT_GENERATOR=(-GNinja)
    # Only the default HTTPS Prefbuff URL uses CMAKE_PREF_HOST.
    CLIENT_HOST_OPTIONS=(-UCMAKE_PREF_HOST)
    if [[ "$WS_PROTOCOL" == "wss" ]]; then
        CLIENT_HOST_OPTIONS=(-DCMAKE_PREF_HOST="$WS_HOST")
    fi
    emcmake cmake -S client -B "$CLIENT_DIR" --log-level=ERROR -Wno-author "${CLIENT_GENERATOR[@]}" -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -Dprotobuf_BUILD_TESTS=OFF -DPLATFORM=Web "${CLIENT_HOST_OPTIONS[@]}" -DCMAKE_WEBSOCKET_URL="$CLIENT_URL" -DCMAKE_POLICY_VERSION_MINIMUM=3.5
fi
cmake --build "$CLIENT_DIR" --target docopt fmt libprotobuf-lite raylib spdlog
cmake --build "$CLIENT_DIR" --target client
