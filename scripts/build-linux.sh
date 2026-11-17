#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
usage='Usage: build-linux.sh [--sanitize|--fuzz] [--skip-tests] [Debug|Release]'
variant=""
configuration="Debug"
run_tests=1
for argument in "$@"; do
  case "$argument" in
    --sanitize) variant="asan" ;;
    --fuzz) variant="fuzz" ;;
    --skip-tests) run_tests=0 ;;
    Debug|Release) configuration="$argument" ;;
    *) printf '%s\n' "$usage" >&2; exit 2 ;;
  esac
done
case "$configuration" in
  Debug) build_dir="$repo_dir/build-linux" ;;
  Release) build_dir="$repo_dir/build-linux-release" ;;
esac
options=()
case "$variant" in
  # ASan + UBSan over the compiler and its unit tests; ctest runs the whole suite under them.
  asan) build_dir="$repo_dir/build-linux-asan"; options+=(-DCRUX_SANITIZE=ON) ;;
  # libFuzzer harnesses (bin: crux-fuzz-<stage>); no tests, fuzz runs are started by hand.
  fuzz) build_dir="$repo_dir/build-linux-fuzz"; options+=(-DCRUX_FUZZ=ON -DBUILD_TESTING=OFF) ;;
esac
if [[ -n "$variant" && "$configuration" == "Release" ]]; then
  build_dir="$build_dir-release"
fi
cmake -S "$repo_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$configuration" \
  -DCMAKE_CXX_COMPILER="${CRUX_CXX:-${CAIRN_CXX:-/usr/bin/clang++-23}}" \
  -DCRUX_CLANG="${CRUX_CLANG:-${CAIRN_CLANG:-/usr/bin/clang-23}}" \
  -DCRUX_LLVM_VERSION="${CRUX_LLVM_VERSION:-${CAIRN_LLVM_VERSION:-23.1.6}}" \
  "${options[@]}"
cmake --build "$build_dir" --parallel "${CRUX_BUILD_JOBS:-${CAIRN_BUILD_JOBS:-4}}"
if [[ "$variant" != "fuzz" && "$run_tests" == 1 ]]; then
  ctest --test-dir "$build_dir" --output-on-failure
fi
