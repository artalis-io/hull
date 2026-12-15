# pledge polyfill patches

Hull vendors Justine Tunney's Linux `pledge()` / `unveil()` polyfill
(jart/pledge, carved out of Cosmopolitan libc) in `vendor/pledge/`, edited in
tree. It is linked into native Linux builds only (`mk/platform/linux.mk`);
a cosmo APE uses the `pledge()` / `unveil()` built into Cosmopolitan's own
libc, which Hull does not patch. Every local change is marked in the source
with a `HULL PATCH NNNN` comment and listed here.

**On an upstream update:** grep the new tree for `HULL PATCH`, confirm each
entry below is still needed, and re-apply the ones that are. Then run
`make e2e-sandbox` on Linux: Test 6 (`tests/sandbox_violation.c`, built against
the polyfill objects, and again with `-DHULL_UNVEIL_TEST_NO_TSYNC=1`), Test 8
(every thread of a running server) and Test 9 (only the main thread at phase
2) are the regression gates.

## Patch 0001 - rseq is allowed, not ENOSYS-stubbed

`libc/calls/pledge-linux.c`: `kPledgeStart` no longer answers `rseq` with
ENOSYS, and `kPledgeDefault` allows it. glibc >= 2.35 registers a restartable
sequences area per thread and treats a registration that fails after an
earlier thread's succeeded as fatal ("rseq registration failed"). Hull's main
thread registers before the sandbox applies, so a thread created afterwards
(DuckDB's worker pool opened from a request handler, and since audit 42 Hull's
own pool workers) would abort the process. `rseq` grants no filesystem,
network or exec reach. See also docs/duckdb_backend_design.md.

## Patch 0002 - TRUNCATE is a file right

`libc/calls/unveil.c`: `FILE_BITS` includes `LANDLOCK_ACCESS_FS_TRUNCATE`
(Landlock ABI >= 3; masked out below that by `State.fs_mask`). Without it a
write grant on an existing FILE could not `O_TRUNC` it.

## Patch 0003 - seccomp filters go to every thread (TSYNC) - audit 42

`libc/calls/pledge-linux.c`, `libc/calls/unveil.c`,
`libc/calls/pledge.internal.h`.

Upstream installs each filter with `prctl(PR_SET_SECCOMP,
SECCOMP_MODE_FILTER)`, which attaches it to the CALLING thread only. Hull's
runners created their worker pool (Keel's `kl_thread_pool_create` starts the
threads at once) before either sandbox phase, so the threads that run
`worker.dispatch` VMs, parse `db.async` replies and run `compute.async` WASM
had no filter at all - and threads share one address space, so a memory-safety
bug in any of them voided the main thread's filter too.

- `hull_seccomp_install(prog)` installs a filter with
  `seccomp(SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, prog)`: every
  thread of the process gets it atomically, and `no_new_privs` is set on each
  where the caller has it. A positive return (a thread whose filter tree is
  not an ancestor of the caller's, so it cannot be synchronised) is a failure
  (EPERM). Only when the `seccomp(2)` system call is missing (Linux < 3.17)
  does it fall back to `prctl`, which covers the calling thread only.
- `sys_pledge_linux` and `unveil_final` (its small truncate / setxattr
  blacklist filter) both go through it.
- The `stdio` promise allows `seccomp(2)` - but only op
  `SECCOMP_SET_MODE_FILTER` with flags exactly `SECCOMP_FILTER_FLAG_TSYNC`
  (`AllowSeccompTsync`, `__NR_seccomp | STDIO`) - so a later `pledge()` /
  `unveil()` can install its filter under the earlier one. A new filter can
  only narrow what the older ones allow (the most restrictive action of all
  attached filters wins), so this grants no authority; `prctl(PR_SET_SECCOMP)`
  was already allowed for the same reason.

## Patch 0004 - the Landlock domain reaches every thread - audit 42

`libc/calls/unveil.c` (`unveil_final`, `unveil_sync_by_signal`).

`landlock_restrict_self(fd, 0)` restricts the calling thread and the threads
it creates later, not the ones that already exist (a GPU driver's or
DuckDB's threads; before audit 43 also Hull's run watchdog, started while the
app loaded). So:

1. Where the kernel has `LANDLOCK_RESTRICT_SELF_TSYNC` (`1U << 3`, Landlock
   ABI >= 8), `unveil(NULL, NULL)` applies the domain to every thread
   atomically. An `EINVAL` (a kernel that reports ABI 8 without the flag)
   falls through to 2.
2. Otherwise every other thread is asked to restrict ITSELF - the libpsx /
   glibc setxid pattern. Before restricting the caller (once restricted it can
   no longer list `/proc/self/task`), each thread in `/proc/self/task` is sent
   `SIGRTMAX - 3` with `tgkill`; the handler sets `no_new_privs` and calls
   `landlock_restrict_self` on the same ruleset, then records its thread id
   and the result. The list is re-read until a round finds no thread it has
   not signalled (up to 16 rounds, `HULL_UNVEIL_SYNC_ROUNDS`), so a thread an
   unrestricted one started meanwhile is reached too. A thread that does not
   answer within 2 s (its signal blocked), whose call failed, or that the
   signal could not be SENT to, and that `/proc/self/task/<tid>` still lists,
   is counted in `hull_unveil_unsynced_threads` (-1 when `/proc/self/task`
   could not be read). Afterwards the signal is set to `SIG_IGN`, so a late
   delivery to a thread that unblocks it cannot take the default action
   (which ends the process).

   Audit 43 made two failure paths fail closed (both marked `HULL PATCH 0004
   (audit 43)`): **only `ESRCH` means a thread has gone.** Any other `tgkill`
   failure - `EAGAIN` once `RLIMIT_SIGPENDING` is used up (`prlimit
   --sigpending=0`), since a real-time signal sent with `tgkill` must be
   queued - leaves the thread unsignalled, and the tally counts it while it
   exists; before, every failure was taken as "gone", so the sync reported
   success with a pre-existing thread unrestricted. **The round cap is a
   failure:** a loop that ends on its 16th round while new threads were still
   appearing returns -1 (unknown) rather than the count of the threads it did
   reach. The test build has a per-round hook
   (`hull_unveil_test_round_hook`, only with `HULL_UNVEIL_TEST_NO_TSYNC`) that
   starts a thread in every round to drive the loop into its cap.

The calling thread and every thread that answered are restricted either way,
and the seccomp filters then go to every thread (patch 0003).
`hull_unveil_sync_mode` reports what was used: 0 = no other thread,
1 = Landlock TSYNC reached other threads, 2 = per-thread signal. (Since audit
43 the other threads are counted before the TSYNC call too, so 0 means "no
other thread" on a TSYNC kernel as well; it used to report 1 there whenever
the flag worked.) The caller decides what an
unsynced thread means: Hull's `hl_sandbox_apply` (`src/hull/sandbox.c`) treats
it as an incomplete backend and refuses to start unless
`--allow-degraded-sandbox`, and logs the mode as `threads: single|tsync|signal`
on the `[sandbox] applied` line.

The handler runs under the phase-1 filter, whose promises (`stdio` +
`unveil`) allow `gettid`, `prctl(PR_SET_NO_NEW_PRIVS)` and
`landlock_restrict_self`; the caller's `tgkill` is `tgkill | SELF`.

`-DHULL_UNVEIL_TEST_NO_TSYNC=1` (test builds only) skips step 1, so
`tests/e2e_sandbox.sh` exercises step 2 on a kernel that has TSYNC too.

**Hull's side of audits 42 and 43.** Independently of these patches, the
worker pool's threads start on the first submit rather than at pool creation
(`src/hull/async/keel.c`, `src/hull/async/poll.c`), which in every runner is
after the phase-2 sandbox, so they are born inside it. That is the only line
of defence for a cosmo APE, whose libc pledge is per-thread and unpatched, so
since audit 43 the watchdogs follow the same rule: the runners call
`hl_run_watchdog_defer()` before the app's top level is loaded and
`hl_run_watchdog_release()` once phase 2 is in place (the top level's
deadline is polled meanwhile, `include/hull/cap/run_watchdog.h`), and stop and
join the WASM watchdog thread a top-level `compute.*` call started
(`hl_wasm_watchdog_quiesce()`) just before phase 2. As a backstop, a cosmo
build on Linux refuses to start (unless `--allow-degraded-sandbox`) when
`/proc/self/task` lists more than one thread as `hl_sandbox_apply` runs.
`tests/e2e_sandbox.sh` Test 9 checks that a server and a CLI whose top level
runs WASM reach phase 2 with `threads: single`.

## Patch 0005 - the tty promise allows the termios2 ioctls

glibc 2.42 implements `tcgetattr` / `tcsetattr` with `TCGETS2` / `TCSETS2` /
`TCSETSW2` / `TCSETSF2` (`struct termios2`, for arbitrary baud rates) instead of
`TCGETS` / `TCSETS*`. Upstream's `tty` promise (`AllowIoctlTty`) allowed only the
old numbers, so a dynamically linked Hull binary - hull itself, or an app built
with it - running on a glibc 2.42 system was killed (SIGSYS) at its first
terminal-settings call: `ctx.stdin:read_secret` / `readSecret` on a terminal, and
the TUI's raw mode. Reported against hscli's `login` on Arch.

The patch adds the four numbers to the same fragment (`HULL_TCGETS2` and kin: the
generic `_IOR` / `_IOW('T', 0x2a..0x2d, struct termios2)` encoding, identical on
x86_64 and aarch64). They read and set exactly what the old four do, so the
promise grants nothing new. Gate: `sandbox_tty.termios2_allowed` in
`tests/sandbox_violation.c` (Test 6), which also checks TIOCSTI stays refused.

## Patch 0006 - no TCP bind after the seal (#1226)

Upstream's ruleset handles filesystem rights only, so under the `inet` promise
a sandboxed process could still `bind(2)` a socket on any address and port.
Hull's server binds its listener before phase 2 (`hl_serve_prebind_listener`
in `serve.c`, adopted by Keel as `listen_fd`), so nothing in the process binds
after it.

The patch adds `hull_unveil_handle_net_bind` (an input, read when the first
`unveil()` creates the ruleset) and `hull_unveil_net_bind_handled` (the
result). With the input set and Landlock ABI 4 or later (Linux 6.7+), the
ruleset also handles `LANDLOCK_ACCESS_NET_BIND_TCP` and no rule ever grants
it, so every TCP bind after `unveil(NULL, NULL)` fails `EACCES`, port 0
included; connect is not handled and stays as before. The attribute struct is
declared in the patch, so the build does not depend on kernel headers that
carry the net field. On an older ABI nothing changes, and the `[sandbox]
applied` line says `bind: kernel` instead of `bind: refused`. `hl_sandbox_apply`
sets the input from `HlSandboxPolicy.allow_bind` (0 for the two runners, the
embedder's `net_inbound` for `hl_embed_seal`). Gate: the "Landlock TCP bind
refusal" case in `tests/sandbox_violation.c` (Test 6) and the `bind: refused`
check in `tests/e2e_sandbox.sh` Test 1 on a Landlock kernel of 6.7 or later.

## Patch 0007 - no delete outside create grants, no TCP connect without outbound

Two rights upstream's ruleset never handled, so Landlock allowed them
everywhere:

- **Deletion.** `LANDLOCK_ACCESS_FS_REMOVE_FILE` and `_REMOVE_DIR` (ABI 1)
  were not in the handled set: a sandboxed process could `unlink` / `rmdir`
  (and rename away) any file or directory its uid could, outside every
  unveiled path. Both are now handled and given by a `c` grant, the one that
  can already create (and so replace) entries; read and write grants do not
  delete. The rights are directory rights, so a file rule masks them out
  (`FILE_BITS`). Every place Hull deletes or renames after phase 2 is under a
  `c` grant: the fs atomic write's rename, SQLite's temp directory and
  internal database, blob stores and the state directory.
- **TCP connect.** `hull_unveil_handle_net_connect` (input) and
  `hull_unveil_net_connect_handled` (result), as patch 0006 does for bind:
  with the input set and Landlock ABI 4 or later, the ruleset handles
  `LANDLOCK_ACCESS_NET_CONNECT_TCP` with no rule, so every TCP connect after
  `unveil(NULL, NULL)` fails `EACCES`. `hl_sandbox_apply` sets it when the
  policy declares no outbound network (`network_outbound` 0: no `hosts`, no
  network database, KV or SSH). Accepting on the prebound listener and
  sockets connected before the seal keep working. This is a port-free
  all-or-nothing switch, not host authorization: an app that declares any
  outbound destination keeps every TCP connect at the kernel level, and the
  `hosts` allowlist stays the capability layer's.

`IOCTL_DEV` (ABI 5) is still not handled. The `[sandbox] applied` line (now
INFO) reports `connect: refused`, `allowed` (outbound declared) or `kernel`
(Landlock below ABI 4). Gates: the "Landlock TCP connect refusal" and
"Landlock delete confinement" cases in `tests/sandbox_violation.c` (Test 6)
and the `connect:` checks in `tests/e2e_sandbox.sh` Tests 1 and 3.

## Patch 0008 - PR_SET_MDWE under stdio

`AllowPrctlStdio` admits `PR_SET_MDWE` (65) and `PR_GET_MDWE` (66), with two
more jumps in the fragment (every offset re-derived; the comment lists the
lines). Memory-deny-write-execute can only be set, never cleared - the
kernel refuses to clear `PR_MDWE_REFUSE_EXEC_GAIN` once set - so admitting it
grants no authority. It lets `hl_sandbox_apply` set it in phase 2, under the
phase-1 filter, once the manifest is known: from then on the kernel refuses
any mapping that is or becomes both writable and executable and any
`mprotect` that adds `PROT_EXEC`, independently of the seccomp filter.
Every legitimate executable mapping (the AOT preload, GPU device init)
happens before phase 1. Kernels before 6.3 return `EINVAL` and the applied
line says `mdwe: unsupported`. `tests/sandbox_violation.c` `test_mdwe`:
under `pledge("stdio prot_exec")`, which lets seccomp pass the `mprotect`,
the `prctl` succeeds and a write-then-exec `mprotect` fails `EACCES`; a
control child without MDWE succeeds.
## Patch 0009 - Landlock scopes: abstract unix sockets and signals

Inputs `hull_unveil_scope_abstract_unix` / `hull_unveil_scope_signal`, set
before the first `unveil()`; outputs `..._handled`. With Landlock ABI 6 or
later the ruleset attribute grows by its `scoped` field (a kernel before ABI
6 refuses the larger size, so it is passed only there; a zero
`handled_access_net` is valid) and carries
`LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET` and `LANDLOCK_SCOPE_SIGNAL`: after
`unveil(NULL, NULL)` the process can neither connect to an abstract-namespace
unix socket created outside its domain nor signal a process outside it.
Patches 0006 / 0007's `..._handled` results now compare against the net-only
struct size. `hl_sandbox_apply` sets both; the applied line reports
`scopes: unix+signal` (or `none` before ABI 6).

Compatibility, checked before enabling them. The server signals only itself
(`raise`, including pledge's violation abort); the command broker and the GPU
compile helper are started before its sandbox, outside its domain, and it
never signals them (pledge already allows `kill` of itself only). Threads
started after phase 2 inherit one domain; on the per-thread path (patch 0004,
no TSYNC) the main thread signals the others before it restricts itself, and
`tests/sandbox_violation.c` checks that a thread that existed at the seal can
still be signalled afterwards. WAMR's blocking-op wakeup (`pthread_kill`) is
reached only from a WASI call, which Hull's guests have none of. Hull uses no
abstract-namespace sockets (its unix sockets are pathnames, which the
filesystem rules cover); with outbound declared, pledge's `unix` promise
otherwise let the server connect to any abstract one (an X11 or D-Bus socket).
Suites run with both scopes on: e2e_sandbox (both builds), the command broker's
test-hook suites, e2e-teardown, e2e-cli-interrupt, e2e-vm-thread,
e2e-read-secret, e2e-tui, e2e-exec, e2e-http, e2e-examples and the unit tests.

