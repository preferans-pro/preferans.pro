#!/bin/bash
# Build the pinned protobuf and abseil as static libraries, with protoc, for a server that links its other
# dependencies dynamically (a static one has them from static-deps.sh); stdout is reserved for the CMake prefix.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root"
sources=(common/deps/abseil-cpp common/deps/protobuf)

# Do not let a caller's package search path influence the private recipe.
unset CMAKE_PREFIX_PATH PKG_CONFIG_PATH

# Refuse modified sources rather than reuse a cache for a different source tree.
cache_key() {
    local source expected actual nested cmd
    {
        sha256sum "$0"
        printf '%s\n' "${CC:-cc}" "${CXX:-c++}" "${CFLAGS:-}" "${CXXFLAGS:-}" "${LDFLAGS:-}" "${AR:-ar}" "${RANLIB:-ranlib}" "${CMAKE_TOOLCHAIN_FILE:-}"
        for cmd in "${CC:-cc}" "${CXX:-c++}" "${AR:-ar}" "${RANLIB:-ranlib}" cmake ninja; do
            command -v "$cmd" || return 1
            "$cmd" --version 2>&1 | head -n 1 || :
        done
        if [[ -n ${CMAKE_TOOLCHAIN_FILE:-} ]]; then sha256sum "$CMAKE_TOOLCHAIN_FILE" || return 1; fi
        for source in "${sources[@]}"; do
            if [[ ! -e $source/.git ]]; then
                echo "Missing $source; run git submodule update --init --recursive" >&2; return 1
            fi
            expected=$(git ls-files -s -- "$source" | awk '$1 == "160000" {print $2}')
            actual=$(git -C "$source" rev-parse HEAD)
            if [[ -z $expected || $actual != "$expected" ]] || [[ -n $(git -C "$source" status --porcelain --untracked-files=normal) ]]; then
                echo "$source is not clean at its pinned commit; restore it before building protobuf" >&2; return 1
            fi
            nested=$(git -C "$source" submodule status --recursive)
            if grep -qE '^[-+U]' <<< "$nested"; then
                echo "Uninitialized or changed nested submodule in $source; run git submodule update --init --recursive" >&2; return 1
            fi
            printf '%s %s\n%s\n' "$source" "$actual" "$nested"
        done
    } | sha256sum | cut -d' ' -f1
}
key=$(cache_key) || exit 1
cache="$root/.cache/static-deps"
mkdir -p "$cache"
exec 9>"$cache/lock"
flock 9

build_cmake_dep() {
    local name=$1 log="$prefix/build/$1.log"
    shift
    printf 'Building pinned dependency: %s\n' "$name" >&2
    {
        cmake -S "$root/common/deps/$name" -B "$prefix/build/$name" -GNinja --log-level=ERROR \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
            -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DBUILD_SHARED_LIBS=OFF "$@" &&
            cmake --build "$prefix/build/$name" &&
            cmake --install "$prefix/build/$name"
    } >"$log" 2>&1 || {
        printf 'Failed to build %s; log: %s\n' "$name" "$log" >&2
        cat -- "$log" >&2
        return 1
    }
}

prefix="$cache/protobuf-$key"
if [[ ! -f $prefix/.complete ]]; then
    # The key is a SHA-256 digest and the target is confined to this cache.
    [[ $key =~ ^[0-9a-f]{64}$ ]] || exit 1
    rm -rf -- "$prefix"
    mkdir -p "$prefix/build"
    build_cmake_dep abseil-cpp -DABSL_ENABLE_INSTALL=ON -DABSL_PROPAGATE_CXX_STD=ON
    build_cmake_dep protobuf -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_TESTS=OFF \
        -Dprotobuf_BUILD_PROTOC_BINARIES=ON -Dprotobuf_INSTALL=ON -Dprotobuf_LOCAL_DEPENDENCIES_ONLY=ON \
        -Dprotobuf_WITH_ZLIB=OFF
    touch "$prefix/.complete"
fi
printf '%s\n' "$prefix"
