#!/usr/bin/env bash
# libFuzzer run of one harness to a RUN COUNT, not a time (gate-speed-t1.md D96): load on the shared host cannot cut
# the coverage. Builds build-linux-fuzz (scripts/build-linux.sh --fuzz), then runs crux-fuzz-HARNESS over a scratch
# seed corpus (the seeds in the tree stay untouched).
# Usage: run-libfuzzer.sh RUNS [HARNESS [SEED_DIR...]]
#   HARNESS manifest (default; P1c: 28200000 runs) seeds tests/fuzz/manifest.
#   HARNESS lexer | parser | checker | borrow | formatter | borrowdiff (frontend stages, tests/fuzz/fuzz_frontend.cpp; R4a.8: borrow,
#   D151) seeds every *.cx under examples/, tests/fuzz/regressions and tests/fuzz/r4 (R4d d6: generics +
#   closures), plus every *.cx under each SEED_DIR.
# D196: RUNS is the total, split over CRUX_FUZZ_WORKERS libFuzzer jobs (default: one per core, `nproc`); each job runs
# ceil(RUNS / WORKERS) inputs (-jobs=W -workers=W, all on the one shared corpus dir), so the total is >= RUNS.
# Exit 0 = every job ran its count, no finding; else libFuzzer's rc and the crash artifacts + per-job logs stay in the
# printed directory.
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
usage='Usage: run-libfuzzer.sh RUNS (a positive integer) [manifest|lexer|parser|checker|borrow|formatter|borrowdiff [SEED_DIR...]]'
runs="${1:-}"
workers="${CRUX_FUZZ_WORKERS:-$(nproc)}"
for value in "$runs" "$workers"; do
  case "$value" in
    ''|*[!0-9]*) printf '%s\n' "$usage (CRUX_FUZZ_WORKERS: a positive integer)" >&2; exit 2 ;;
  esac
  if [[ "$value" -lt 1 ]]; then
    printf '%s\n' "$usage (CRUX_FUZZ_WORKERS: a positive integer)" >&2
    exit 2
  fi
done
target="${2:-manifest}"
case "$target" in
  manifest|lexer|parser|checker|borrow|formatter|borrowdiff) ;;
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
per_job=$(( (runs + workers - 1) / workers ))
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
  done < <(find "$repo_dir/examples" "$repo_dir/tests/fuzz/regressions" "$repo_dir/tests/fuzz/r4" "${extra_seeds[@]}" -name '*.cx' -type f \
             -size -"$((frontend_max_len + 1))"c -print0)
  printf '%s\n' "run-libfuzzer: $seed seeds"
  limits=("-max_len=$frontend_max_len")
fi
printf '%s\n' "run-libfuzzer: $harness $workers jobs x -runs=$per_job = $(( per_job * workers )) runs (>= $runs) ${limits[*]} (work $work)"
status=0
if [[ "$workers" -eq 1 ]]; then
  "$harness" "$work/corpus" "-runs=$per_job" "${limits[@]}" "-artifact_prefix=$work/artifacts/" || status=$?
else
  # -jobs writes fuzz-<n>.log into the current directory; its parent exits non-zero when any job did.
  (cd "$work" && "$harness" "$work/corpus" "-runs=$per_job" "${limits[@]}" "-jobs=$workers" "-workers=$workers" \
    "-artifact_prefix=$work/artifacts/") || status=$?
  # A job's own result lines ("Done N runs" = its count reached) are the proof every job finished its share.
  done_jobs="$(cat "$work"/fuzz-*.log 2>/dev/null | grep -c '^Done [0-9]* runs' || true)"
  printf '%s\n' "run-libfuzzer: $done_jobs of $workers jobs reached -runs=$per_job"
  if [[ "$status" -eq 0 && "$done_jobs" -ne "$workers" ]]; then
    status=1
  fi
fi
if [[ "$status" -eq 0 ]]; then
  rm -rf "$work"
else
  printf '%s\n' "run-libfuzzer: libFuzzer exited $status; artifacts and job logs kept in $work" >&2
fi
exit "$status"
