#!/bin/bash
# Locate or build a native host protoc matching common/deps/protobuf.
# Stdout is reserved for the protoc binary path; all logs and errors go to stderr.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd -P)
common_git_dir=$(git -C "$root" rev-parse --path-format=absolute --git-common-dir)
common_root=$(dirname "$common_git_dir")

version_header="$root/common/deps/protobuf/src/google/protobuf/runtime_version.h"
expected_version=$(awk '/^#define PROTOBUF_OSS_VERSION / {print $3; exit}' "$version_header")
if [[ -z $expected_version ]]; then
    echo "Failed to read PROTOBUF_OSS_VERSION from $version_header" >&2
    exit 1
fi

matches_version() {
    local dir=$1
    [[ -f $dir/.complete && -x $dir/bin/protoc && -f $dir/include/google/protobuf/runtime_version.h ]] || return 1
    local found
    found=$(awk '/^#define PROTOBUF_OSS_VERSION / {print $3; exit}' "$dir/include/google/protobuf/runtime_version.h")
    [[ $found == "$expected_version" ]]
}

# Compute a cache key for a host protoc build (same clean-submodule checks as scripts/static-deps.sh).
cache_key() {
    local source expected actual nested cmd
    {
        sha256sum "$0"
        printf '%s\n' protoc "${CC:-cc}" "${CXX:-c++}" "${CFLAGS:-}" "${CXXFLAGS:-}" "${LDFLAGS:-}" "${AR:-ar}" "${RANLIB:-ranlib}"
        for cmd in "${CC:-cc}" "${CXX:-c++}" "${AR:-ar}" "${RANLIB:-ranlib}" cmake ninja; do
            command -v "$cmd" || return 1
            "$cmd" --version 2>&1 | head -n 1 || :
        done
        for source in common/deps/abseil-cpp common/deps/protobuf; do
            if [[ ! -e $root/$source/.git ]]; then
                echo "Missing $source; run git submodule update --init --recursive" >&2
                return 1
            fi
            expected=$(git -C "$root" ls-files -s -- "$source" | awk '$1 == "160000" {print $2}')
            actual=$(git -C "$root/$source" rev-parse HEAD)
            if [[ -z $expected || $actual != "$expected" ]] || [[ -n $(git -C "$root/$source" status --porcelain --untracked-files=normal) ]]; then
                echo "$source is not clean at its pinned commit; restore it before building host protoc" >&2
                return 1
            fi
            nested=$(git -C "$root/$source" submodule status --recursive)
            if grep -qE '^[-+U]' <<< "$nested"; then
                echo "Uninitialized or changed nested submodule in $source; run git submodule update --init --recursive" >&2
                return 1
            fi
            printf '%s %s\n%s\n' "$source" "$actual" "$nested"
        done
    } | sha256sum | cut -d' ' -f1
}

# Fast path: reuse an existing matching protoc-* or base-* static-deps entry.
search_roots=("$root")
if [[ $common_root != "$root" ]]; then
    search_roots+=("$common_root")
fi

protoc_key=$(cache_key) || exit 1
for sr in "${search_roots[@]}"; do
    candidate="$sr/.cache/static-deps/protoc-$protoc_key"
    if matches_version "$candidate"; then
        printf '%s\n' "$candidate/bin/protoc"
        exit 0
    fi
done

shopt -s nullglob
base_candidates=()
for sr in "${search_roots[@]}"; do
    for dir in "$sr/.cache/static-deps"/base-*; do
        [[ -d $dir ]] && base_candidates+=("$dir")
    done
done
shopt -u nullglob

if (( ${#base_candidates[@]} > 0 )); then
    while IFS= read -r dir; do
        if matches_version "$dir"; then
            printf '%s\n' "$dir/bin/protoc"
            exit 0
        fi
    done < <(ls -1dt -- "${base_candidates[@]}")
fi

# Fallback: build native abseil + protobuf (with protoc) into $common_root/.cache/static-deps/protoc-$protoc_key.
unset CMAKE_PREFIX_PATH PKG_CONFIG_PATH CMAKE_TOOLCHAIN_FILE
cache="$common_root/.cache/static-deps"
mkdir -p "$cache"
exec 9>"$cache/lock"
flock 9

prefix="$cache/protoc-$protoc_key"
if matches_version "$prefix"; then
    printf '%s\n' "$prefix/bin/protoc"
    exit 0
fi

[[ $protoc_key =~ ^[0-9a-f]{64}$ ]] || exit 1
rm -rf -- "$prefix"
mkdir -p "$prefix/build"
jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { echo 'CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer' >&2; exit 1; }
export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"

log_dependency() {
    local name=$1 status
    shift
    local log="$prefix/build/$name.log"
    printf 'Building host dependency: %s\n' "$name" >&2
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

log_dependency abseil build_cmake_dep abseil common/deps/abseil-cpp -DABSL_ENABLE_INSTALL=ON -DABSL_PROPAGATE_CXX_STD=ON
log_dependency protobuf build_cmake_dep protobuf common/deps/protobuf -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=ON -Dprotobuf_INSTALL=ON -Dprotobuf_LOCAL_DEPENDENCIES_ONLY=ON -Dprotobuf_WITH_ZLIB=OFF
touch "$prefix/.complete"

printf '%s\n' "$prefix/bin/protoc"
