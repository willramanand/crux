#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
usage='Usage: build-linux.sh [--sanitize|--tsan|--fuzz] [--skip-tests] [Debug|Release]'
variant=""
configuration="Debug"
run_tests=1
for argument in "$@"; do
  case "$argument" in
    --sanitize) variant="asan" ;;
    --tsan) variant="tsan" ;;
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
  # ThreadSanitizer (P1c 13, G10): the whole suite, races in the parallel codegen pool fail it
  # (a report makes the process exit 66).
  tsan) build_dir="$repo_dir/build-linux-tsan"; options+=(-DCRUX_SANITIZE_THREAD=ON) ;;
  # libFuzzer harnesses (bin: crux-fuzz-<stage>); no tests, fuzz runs are started by hand.
  fuzz) build_dir="$repo_dir/build-linux-fuzz"; options+=(-DCRUX_FUZZ=ON -DBUILD_TESTING=OFF) ;;
esac
if [[ -n "$variant" && "$configuration" == "Release" ]]; then
  build_dir="$build_dir-release"
fi
# Pre-rename environment names (the interim name's, then CAIRN_*) apply only when CRUX_* is unset.
cxx="${CRUX_CXX:-${COVAL_CXX:-${CAIRN_CXX:-/usr/bin/clang++-23}}}" # rename-crux:keep
clang="${CRUX_CLANG:-${COVAL_CLANG:-${CAIRN_CLANG:-/usr/bin/clang-23}}}" # rename-crux:keep
llvm_version="${CRUX_LLVM_VERSION:-${COVAL_LLVM_VERSION:-${CAIRN_LLVM_VERSION:-23.1.6}}}" # rename-crux:keep
nproc_val="$(nproc 2>/dev/null || echo 4)"
default_jobs=$(( nproc_val > 16 ? 16 : nproc_val ))
jobs="${CRUX_BUILD_JOBS:-${COVAL_BUILD_JOBS:-${CAIRN_BUILD_JOBS:-$default_jobs}}}" # rename-crux:keep
cmake -S "$repo_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$configuration" \
  -DCMAKE_CXX_COMPILER="$cxx" \
  -DCRUX_CLANG="$clang" \
  -DCRUX_LLVM_VERSION="$llvm_version" \
  "${options[@]}"
cmake --build "$build_dir" --parallel "$jobs"
if [[ "$variant" != "fuzz" && "$run_tests" == 1 ]]; then
  # The std examples and integration tests link the staged libraries beside cruxc.
  export CRUX_BUILD_JOBS="$jobs"
  CRUX_CLANG="$clang" python3 -I "$repo_dir/scripts/stage_vendors.py" "$build_dir" --fetch
  # D292: gdb / cdb cases (label debugger-ext) run in their own gate (gates.ps1 G11), not here.
  # perf-target: a known-red perf goal (frontend-scaling until a2b), run on demand with `ctest -L perf-target`.
  if [[ "$variant" == "tsan" ]]; then
    ctest_jobs="${CRUX_CTEST_JOBS:-1}"
  else
    ctest_jobs="${CRUX_CTEST_JOBS:-$default_jobs}"
  fi
  ctest --test-dir "$build_dir" -j "$ctest_jobs" -LE 'debugger-ext|perf-target' --output-on-failure
fi
# Second TSan check: a report printed by a test that tolerates stderr noise (exit 0) must still fail G10.
if [[ "$variant" == "tsan" && "$run_tests" == 1 ]]; then
  # No log = nothing was checked (ctest wrote elsewhere or ran nothing): fail, never pass silently.
  if [[ ! -f "$build_dir/Testing/Temporary/LastTest.log" ]]; then
    printf '%s\n' "build-linux: no ctest log at $build_dir/Testing/Temporary/LastTest.log to check for ThreadSanitizer reports" >&2
    exit 1
  fi
  if grep -q 'WARNING: ThreadSanitizer' "$build_dir/Testing/Temporary/LastTest.log"; then
    printf '%s\n' 'build-linux: ThreadSanitizer reported in the ctest log' >&2
    exit 1
  fi
fi
