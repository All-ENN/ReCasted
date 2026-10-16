# tools/hostdbg — host-side debugging helpers (LD_PRELOAD, no rebuilds)

All output goes to files; nothing touches the game dump.

* `mt2.c` → `mt2.so`: malloc interposer with redzones + double-free detection +
  backtraces. Unknown (foreign) pointers pass through to the real allocator.
  `cc -shared -fPIC -o mt2.so mt2.c`
  Usage: `MT_LOG=/tmp/x.log LD_PRELOAD=$PWD/mt2.so <game>`.
  Proven uses: caught nothing of ours (clean), which itself exonerated our heap
  handling; glibc fortify aborts still surface normally.
* `mt3.c` → `mt3.so`: interposes `__fortify_fail` to dump a backtrace, then
  re-aborts. NOTE: intra-libc calls bypass LD_PRELOAD, so this only fires when
  reachable — when it stays silent, use libSegFault instead (found in the Steam
  runtime tree on this host).
