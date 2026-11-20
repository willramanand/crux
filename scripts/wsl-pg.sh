#!/usr/bin/env bash
# Process-group wrapper for the WSL parts of scripts/phase_end.ps1 (gate-speed-t1.md `### 5`): run as
# `setsid -w bash wsl-pg.sh PIDFILE cmd args...`. setsid makes this shell a session + group leader, so its pid is the
# process group id of the part; the pid is recorded in PIDFILE and the command takes over the pid (exec), so
# every child it starts (ninja, ctest, fuzzers, sleeps) is in the group. On a timeout or Ctrl+C the runner reads the
# recorded id and kills exactly that group: Process.Kill on wsl.exe alone leaves the Linux side running.
set -euo pipefail
if [[ $# -lt 2 ]]; then
  printf '%s\n' 'Usage: wsl-pg.sh PIDFILE command [args...]' >&2
  exit 2
fi
pidfile="$1"
shift
printf '%s\n' "$$" > "$pidfile"
exec "$@"
