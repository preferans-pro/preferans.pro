#!/bin/bash
# Build private static dependencies; stdout is reserved for the CMake prefix list.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root"
protocol=${1:?expected ws or wss}
[[ $protocol == ws || $protocol == wss ]] || exit 1
base_sources=(common/deps/fmt common/deps/docopt.cpp common/deps/date common/deps/spdlog
              server/deps/SQLiteCpp server/deps/botan common/deps/abseil-cpp common/deps/protobuf)

# Do not let a caller's package search path influence the private recipe.
unset CMAKE_PREFIX_PATH PKG_CONFIG_PATH

# Refuse modified sources rather than reuse a cache for a different source tree.
# Submodule status also catches uninitialized or modified nested dependencies.
cache_key() {
    local kind=$1; shift
    local source expected actual nested cmd
    {
        sha256sum "$0"
        printf '%s\n' "$kind" "${CC:-cc}" "${CXX:-c++}" "${CFLAGS:-}" "${CXXFLAGS:-}" "${LDFLAGS:-}" "${AR:-ar}" "${RANLIB:-ranlib}" "${CMAKE_TOOLCHAIN_FILE:-}"
        local -a commands=("${CC:-cc}" "${CXX:-c++}" "${AR:-ar}" "${RANLIB:-ranlib}" make)
        if [[ $kind == base ]]; then commands+=(cmake ninja python3); else commands+=(perl); fi
        for cmd in "${commands[@]}"; do
            command -v "$cmd" || return 1
            "$cmd" --version 2>&1 | head -n 1 || :
        done
        if [[ -n ${CMAKE_TOOLCHAIN_FILE:-} ]]; then sha256sum "$CMAKE_TOOLCHAIN_FILE" || return 1; fi
        for source in "$@"; do
            if [[ ! -e $source/.git ]]; then
                echo "Missing $source; run git submodule update --init --recursive" >&2; return 1
            fi
            expected=$(git ls-files -s -- "$source" | awk '$1 == "160000" {print $2}')
            actual=$(git -C "$source" rev-parse HEAD)
            if [[ -z $expected || $actual != "$expected" ]] || [[ -n $(git -C "$source" status --porcelain --untracked-files=normal) ]]; then
                echo "$source is not clean at its pinned commit; restore it before building static dependencies" >&2; return 1
            fi
            nested=$(git -C "$source" submodule status --recursive)
            if grep -qE '^[-+U]' <<< "$nested"; then
                echo "Uninitialized or changed nested submodule in $source; run git submodule update --init --recursive" >&2; return 1
            fi
            printf '%s %s\n%s\n' "$source" "$actual" "$nested"
        done
    } | sha256sum | cut -d' ' -f1
}
base_key=$(cache_key base "${base_sources[@]}") || exit 1
if [[ $protocol == wss ]]; then
    ssl_key=$(cache_key openssl server/deps/openssl) || exit 1
fi
cache="$root/.cache/static-deps"
mkdir -p "$cache"
# Serialize builders, including cleanup of incomplete installs.
exec 9>"$cache/lock"
flock 9

# Show one line per dependency and keep the full output for failures.
log_dependency() {
    local name=$1 status
    shift
    local log="$prefix/build/$name.log"
    printf 'Building static dependency: %s\n' "$name" >&2
    if "$@" >"$log" 2>&1; then
        return 0
    else
        status=$?
        printf 'Failed to build %s (exit %s); log: %s\n' "$name" "$status" "$log" >&2
        cat -- "$log" >&2
        return "$status"
    fi
}

build_cmake_dep() {
    local name=$1 source=$2
    shift 2
    cmake -S "$root/$source" -B "$prefix/build/$name" -GNinja --log-level=ERROR \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DBUILD_SHARED_LIBS=OFF "$@" &&
        cmake --build "$prefix/build/$name" &&
        cmake --install "$prefix/build/$name"
}

cmake_dep() {
    log_dependency "$1" build_cmake_dep "$@"
}

build_botan() (
    cd "$prefix/build/botan" &&
        python3 "$root/server/deps/botan/configure.py" --prefix="$prefix" --build-targets=static --without-documentation &&
        make -j"$jobs" libs &&
        make install
)

build_openssl() (
    # Asio handles sockets; OpenSSL only needs the in-memory TLS BIO.
    cd "$prefix/build" &&
        "$root/server/deps/openssl/Configure" --prefix="$prefix" no-shared no-dso no-module no-sock no-tests no-docs &&
        make -j"$jobs" build_libs &&
        make install_dev
)

prefix="$cache/base-$base_key"
if [[ ! -f $prefix/.complete ]]; then
    # The key is a SHA-256 digest and the target is confined to this cache.
    [[ $base_key =~ ^[0-9a-f]{64}$ ]] || exit 1
    rm -rf -- "$prefix"
    mkdir -p "$prefix/build"
    jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}
    [[ $jobs =~ ^[1-9][0-9]*$ ]] || { echo 'CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer' >&2; exit 1; }
    export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"
    cmake_dep fmt common/deps/fmt -DFMT_TEST=OFF
    cmake_dep docopt common/deps/docopt.cpp
    cmake_dep date common/deps/date -DBUILD_TZ_LIB=ON -DUSE_SYSTEM_TZ_DB=ON
    cmake_dep spdlog common/deps/spdlog -DSPDLOG_FMT_EXTERNAL=ON -DSPDLOG_INSTALL=ON
    cmake_dep sqlitecpp server/deps/SQLiteCpp -DSQLITECPP_INTERNAL_SQLITE=ON -DSQLITE_OMIT_LOAD_EXTENSION=ON
    mkdir -p "$prefix/build/botan"
    log_dependency botan build_botan
    cmake_dep abseil common/deps/abseil-cpp -DABSL_ENABLE_INSTALL=ON -DABSL_PROPAGATE_CXX_STD=ON
    cmake_dep protobuf common/deps/protobuf -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=ON -Dprotobuf_INSTALL=ON -Dprotobuf_LOCAL_DEPENDENCIES_ONLY=ON -Dprotobuf_WITH_ZLIB=OFF
    touch "$prefix/.complete"
fi
base_prefix=$prefix
if [[ $protocol == wss ]]; then
    prefix="$cache/openssl-$ssl_key"
    if [[ ! -f $prefix/.complete ]]; then
        [[ $ssl_key =~ ^[0-9a-f]{64}$ ]] || exit 1
        rm -rf -- "$prefix"
        mkdir -p "$prefix/build"
        jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}
        [[ $jobs =~ ^[1-9][0-9]*$ ]] || { echo 'CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer' >&2; exit 1; }
        log_dependency openssl build_openssl
        touch "$prefix/.complete"
    fi
    printf '%s;%s\n' "$prefix" "$base_prefix"
else
    printf '%s\n' "$base_prefix"
fi
