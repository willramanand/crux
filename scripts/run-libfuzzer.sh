#!/usr/bin/env bash
# libFuzzer run of the cache-manifest harness to a RUN COUNT, not a time (gate-speed-t1.md D96): load on the shared
# host cannot cut the coverage. Builds build-linux-fuzz (scripts/build-linux.sh --fuzz), then runs
# crux-fuzz-manifest over a scratch copy of tests/fuzz/manifest (the seed corpus in the tree stays untouched).
# Usage: run-libfuzzer.sh RUNS    (P1c: 28200000). Exit 0 = RUNS executions, no finding; else libFuzzer's rc and the
# crash artifacts stay in the printed directory.
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
runs="${1:-}"
case "$runs" in
  ''|*[!0-9]*) printf '%s\n' 'Usage: run-libfuzzer.sh RUNS (a positive integer)' >&2; exit 2 ;;
esac
if [[ "$runs" -lt 1 ]]; then
  printf '%s\n' 'Usage: run-libfuzzer.sh RUNS (a positive integer)' >&2
  exit 2
fi
bash "$repo_dir/scripts/build-linux.sh" --fuzz
build_dir="$repo_dir/build-linux-fuzz"
harness="$(find "$build_dir" -maxdepth 2 -name crux-fuzz-manifest -type f | head -n 1)"
if [[ -z "$harness" ]]; then
  printf '%s\n' "run-libfuzzer: crux-fuzz-manifest not found under $build_dir" >&2
  exit 1
fi
work="$(mktemp -d)"
mkdir -p "$work/corpus" "$work/artifacts"
cp -r "$repo_dir/tests/fuzz/manifest/." "$work/corpus/"
printf '%s\n' "run-libfuzzer: $harness -runs=$runs (work $work)"
status=0
"$harness" "$work/corpus" "-runs=$runs" "-artifact_prefix=$work/artifacts/" || status=$?
if [[ "$status" -eq 0 ]]; then
  rm -rf "$work"
else
  printf '%s\n' "run-libfuzzer: libFuzzer exited $status; artifacts kept in $work/artifacts" >&2
fi
exit "$status"
