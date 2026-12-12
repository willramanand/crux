# Completion prewarm and workspace backoff

The editor holds a due workspace build while a cancelled completion prewarm waits
to retry. A request for another document must interrupt that prewarm. A prewarm
that finishes first leaves a usable probe base and gives the server no reason
to hold the workspace build.

The Linux failure showed three prewarms kept and none cancelled. Holding the
workspace build alone left the tiny main document free to finish before the
first request. Exercise the existing cancellation path by holding probes of
that document as well. Use the start-of-job form of the internal stall hook
for this full probe. Keep the explicit poll form for tests that cancel inside
a recheck.

Observe a new prewarm after the edit before sending requests for the library.
Require a cancellation, a workspace hold and the existing bound on cancelled
workspace builds. After requests stop, require the active probe base and a fresh
workspace. Keep the production debounce, backoff limits and event ordering intact.
