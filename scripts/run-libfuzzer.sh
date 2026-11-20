#!/usr/bin/env bash
# libFuzzer run of one harness to a RUN COUNT, not a time (gate-speed-t1.md D96): load on the shared host cannot cut
# the coverage. Builds build-linux-fuzz (scripts/build-linux.sh --fuzz), then runs crux-fuzz-HARNESS over a scratch
# seed corpus (the seeds in the tree stay untouched).
# Usage: run-libfuzzer.sh RUNS [HARNESS [SEED_DIR...]]
#   HARNESS manifest (default; P1c: 28200000 runs) seeds tests/fuzz/manifest.
#   HARNESS lexer | parser | checker | borrow | formatter (frontend stages, tests/fuzz/fuzz_frontend.cpp; R4a.8: borrow,
#   D151) seeds every *.cx under examples/ and tests/fuzz/regressions, plus every *.cx under each SEED_DIR.
# Exit 0 = RUNS executions, no finding; else libFuzzer's rc and the crash artifacts stay in the printed directory.
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
usage='Usage: run-libfuzzer.sh RUNS (a positive integer) [manifest|lexer|parser|checker|borrow|formatter [SEED_DIR...]]'
runs="${1:-}"
case "$runs" in
  ''|*[!0-9]*) printf '%s\n' "$usage" >&2; exit 2 ;;
esac
if [[ "$runs" -lt 1 ]]; then
  printf '%s\n' "$usage" >&2
  exit 2
fi
target="${2:-manifest}"
case "$target" in
  manifest|lexer|parser|checker|borrow|formatter) ;;
  *) printf '%s\n' "$usage" >&2; exit 2 ;;
esac
extra_seeds=("${@:3}")
if [[ "$target" == manifest && "${#extra_seeds[@]}" -gt 0 ]]; then
  printf '%s\n' "run-libfuzzer: SEED_DIR is for the frontend stages only" >&2
  exit 2
fi
for dir in "${extra_seeds[@]}"; do
  if [[ ! -d "$dir" ]]; then
    printf '%s\n' "run-libfuzzer: seed directory $dir not found" >&2
    exit 2
  fi
done
bash "$repo_dir/scripts/build-linux.sh" --fuzz
build_dir="$repo_dir/build-linux-fuzz"
harness="$(find "$build_dir" -maxdepth 2 -name "crux-fuzz-$target" -type f | head -n 1)"
if [[ -z "$harness" ]]; then
  printf '%s\n' "run-libfuzzer: crux-fuzz-$target not found under $build_dir" >&2
  exit 1
fi
# Frontend stages: inputs up to 16 KiB (D151). Bigger seeds are the suite's scaling probes, which run at
# ~36 exec/s and starve the mutation budget; the work budget and depth guards they test have their own tests.
frontend_max_len=16384
limits=()
work="$(mktemp -d)"
mkdir -p "$work/corpus" "$work/artifacts"
if [[ "$target" == manifest ]]; then
  cp -r "$repo_dir/tests/fuzz/manifest/." "$work/corpus/"
else
  # Flat copy, numbered: seed trees reuse file names (main.cx) across directories.
  seed=0
  while IFS= read -r -d '' file; do
    seed=$((seed + 1))
    cp "$file" "$work/corpus/seed-$seed.cx"
  done < <(find "$repo_dir/examples" "$repo_dir/tests/fuzz/regressions" "${extra_seeds[@]}" -name '*.cx' -type f \
             -size -"$((frontend_max_len + 1))"c -print0)
  printf '%s\n' "run-libfuzzer: $seed seeds"
  limits=("-max_len=$frontend_max_len")
fi
printf '%s\n' "run-libfuzzer: $harness -runs=$runs ${limits[*]} (work $work)"
status=0
"$harness" "$work/corpus" "-runs=$runs" "${limits[@]}" "-artifact_prefix=$work/artifacts/" || status=$?
if [[ "$status" -eq 0 ]]; then
  rm -rf "$work"
else
  printf '%s\n' "run-libfuzzer: libFuzzer exited $status; artifacts kept in $work/artifacts" >&2
fi
exit "$status"
