#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
configuration="${1:-Debug}"
case "$configuration" in
  Debug) build_dir="$repo_dir/build-linux" ;;
  Release) build_dir="$repo_dir/build-linux-release" ;;
  *) printf '%s\n' 'Usage: build-linux.sh [Debug|Release]' >&2; exit 2 ;;
esac
cmake -S "$repo_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$configuration" \
  -DCMAKE_CXX_COMPILER="${CAIRN_CXX:-/usr/bin/clang++-23}" \
  -DCAIRN_CLANG="${CAIRN_CLANG:-/usr/bin/clang-23}" \
  -DCAIRN_LLVM_VERSION="${CAIRN_LLVM_VERSION:-23.1.6}"
cmake --build "$build_dir" --parallel "${CAIRN_BUILD_JOBS:-4}"
ctest --test-dir "$build_dir" --output-on-failure
