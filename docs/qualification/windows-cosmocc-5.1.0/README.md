# Windows qualification: cosmocc 4.0.2 vs 5.1.0 (issue #1375)

Investigation record for the Windows unit-suite regressions found after the
cosmocc 5.1.0 migration (#1372, merged 138b775f8). It records evidence and
proposed correction boundaries only: no runtime change is made here, no
failure is added to the Windows KNOWN list, and the Windows qualification
gate stays red until each item below is resolved.

Independent of #1373 (toolchain probe) and #1374 (Cosmopolitan workaround
qualification). Neither PR touches `src/`, so every failure below is
inherited from main.

## 1. Controlled baseline

| | |
|---|---|
| Source | `1da5d9e41` (main), identical worktree per toolchain |
| Host | edge, Windows 10.0.26300.10253, single NTFS volume `C:` |
| Toolchains | cosmocc 4.0.2 (GCC 14.1.0), cosmocc 5.1.0 (GCC 16.2.0) |
| Build | `make CC=cosmocc AR=ar HL_OPT=-O0 HL_ENABLE_WASM=1 -k`, GNU make 4.4.1, a `-j4` pass with a compiler stall watchdog then a `-j1` completion pass, identical for both |
| Tests | the 37 ENFORCED suites, 3 runs each |
| Harness | `harness/baseline.sh`, `harness/blrun.sh`, `harness/hangkill.ps1` |
| Evidence | `evidence/baseline.out`, `evidence/edge-baseline-logs.tar.xz` (every build and suite log); versions, revisions, host details and hashes in `MANIFEST.md` |

Every result was identical across the three runs.

### 1.1 The twelve confirmed regressions (pass on 4.0.2, fail on 5.1.0)

| Suite | Test(s) | Root cause | Category |
|---|---|---|---|
| test_blob | 7: `put_verified_refuses_bytes_that_do_not_match_the_id`, `put_durable_round_trips`, `get_empty_returns_null_buffer`, `streaming_write_hashes_on_the_fly`, `shard_depth_2_layout`, `hl_blob_store_keyed.empty_payload_is_valid`, `hl_blob_store_keyed.get_rejects_huge_stat_size` | O_NOATIME (§2) | changed platform semantics + Hull assumption |
| test_lua | `lua_audit4.code_cache_entries_are_sealed` | O_NOATIME (§2) | same |
| test_host | `host.pid_alive_tells_a_running_process_from_a_gone_one` | process identity (§4) | changed platform semantics + Hull assumption |
| test_tool | `unveil_check_allowed`, `unveil_check_denied` | `/tmp` no longer resolves (#1557) (§3.1) | changed platform semantics; fails closed |
| test_fs | `hl_cap_fs.validate_rejects_symlink_escape` | pre-existing validator defect exposed by #1557 (§3.2) | Hull defect, toolchain-independent |

### 1.2 Kept separate from the twelve

- `test_db: hl_cap_db.table_value_and_file_scans_are_linear` fails on
  **both** toolchains (1/1/1 each). A timing assertion on this host; not a
  cosmocc regression. Not investigated further here.
- `test_compiler`: three failures (`compile_hello`, `compile_with_include_dir`,
  `compile_app_registry_pattern`) appeared in one earlier 5.1.0 run on edge
  and did not recur in this baseline (0/0/0 on both). Classified as
  nondeterministic / host-specific until reproduced.
- **Old-compiler build wedge.** Under 4.0.2 the parallel build wedged a
  `cc1` process in 2 of 2 parallel builds (earlier run: three cc1 at ~5 CPU s
  each, no progress for 1h45m, `-j8`; this run: `vendor/log.c`, 5 CPU s,
  killed by the watchdog, `-j4`). The same objects compile in ~10 s alone,
  both from an ssh session and from a WMI-launched one. 5.1.0 did not wedge
  in its one parallel build. This matches the known 4.0.2 `cc1` wedge, #462
  (about 12% of large-TU compiles on Windows, a crash inside cosmo's malloc
  that cannot report itself; `.github/scripts/make-watched.sh`). Two samples
  do not show the defect is fixed in 5.1.0, and it is not claimed to be.

## 2. O_NOATIME (8 of the 12)

**Repro:** `repro/o_noatime_open.c`.

| | cosmocc 4.0.2 | cosmocc 5.1.0 |
|---|---|---|
| `O_NOATIME` value | `0` | `0x40000` |
| `openat(..., O_RDONLY\|O_NOATIME)` on Windows | succeeds (flag is a no-op) | `-1`, `EINVAL` |

`src/hull/shared/blob_store.c` assumes (its comment says so) that Cosmo has
no `O_NOATIME` and defines it to 0 under `#ifndef`. 5.1.0's headers define it,
so the `track_access = 0` read path passes a Linux-only flag that Windows
rejects. The fallback retries only on `EPERM`, so every such read fails.
Effect on Windows: `blob.get` / `hl_blob_store_get` with `track_access = 0`
fail, and every sealed code cache (Lua / JS bytecode, templates) always
misses. Fails closed; not a security issue.

### 2.1 Can `track_access = false` be preserved on Windows?

**Repro:** `repro/atime_observer.c` + `repro/atime_observer.ps1`. Each access
runs in its own cosmo process, and the access time is read by Windows itself
(`[IO.File]::GetLastAccessTime`). A cosmo `stat()` is not a usable observer
(see the stat row). Measured on edge (NTFS, `DisableLastAccess = 2`,
system-managed), identical under both toolchains:

| Access by Hull's process | Moves the Windows last-access time? |
|---|---|
| `open` + `read` + `close` via a descriptor | no |
| the blob reader's flags (`O_CLOEXEC\|O_NOFOLLOW\|O_NONBLOCK`) + `fstat` + `read` | no |
| path `stat()` | **yes**, under 4.0.2 and 5.1.0 |
| read, then `futimens(saved atime, UTIME_OMIT)` | no |

Findings:

1. The contract "`track_access = false` never moves atime" was **never
   qualified on Windows**. Under 4.0.2 the flag was silently 0, and the test
   `hl_cap_blob.track_access_false_preserves_atime` skips whenever its own
   probe sees atime move. On edge it moves because the probe observes through
   `stat()`, which itself bumps it, so the test has skipped on edge under both
   toolchains. The hosted runner does not skip, and fails there under 5.1.0
   on the O_NOATIME open. That is the ninth blob failure, seen only on the
   hosted runner.
2. Whether a descriptor read moves the access time depends on the volume's
   last-access policy. On the measured host it does not, so suppression is
   not needed there. Hosts with `DisableLastAccess = 0` were not measured.
3. Hull's own path `stat()` calls move the access time on Windows: the blob
   `stat` / `exists` / cleanup walks, and the test's own observation. That
   affects the atime-based LRU order regardless of `track_access`. It is
   pre-existing and toolchain-independent.

### 2.2 Proposed correction boundary (not implemented)

One platform capability, not caller or test workarounds:

- A host capability in `shared/host` (e.g. `hl_host_open_noatime_flags()`).
  It returns the Linux `O_NOATIME` only where the running kernel honours it:
  native Linux, or a cosmo APE whose host is Linux (`IsLinux()`). Elsewhere
  it returns 0. No unconditional `EINVAL` fallback. The existing `EPERM`
  fallback stays for Linux non-owners. On Windows, where descriptor reads
  were measured not to move the time, the flag is simply not requested.
- If qualification shows a Windows host where descriptor reads do move the
  access time, the Windows branch of the same capability restores the saved
  access time on the descriptor before close (`futimens` with `UTIME_OMIT`
  for mtime). That was measured effective. A handle-level Win32 suppression
  (`SetFileTime` with a `-1` last-access value) is the alternative, still to
  be checked under Cosmopolitan.
- Qualification must observe the access time without perturbing it. On
  Windows that means a Win32 attribute query (`GetFileAttributesExW`), not
  `stat()`. It must run on a host where descriptor reads do move the access
  time; successful reads alone do not qualify it. The skip in
  `track_access_false_preserves_atime` must not be how Windows passes.
- The path-`stat()` side effect (finding 3) is a separate item and needs its
  own decision on the LRU contract.

## 3. Security invariants

**Repro:** `repro/security_probes.patch`, applied by
`harness/run_security_probes.sh` to the baseline worktree.
**Evidence:** `evidence/security_probes.out`.

### 3.1 Unveil (`hl_tool_unveil_*`)

| Check | 4.0.2 | 5.1.0 |
|---|---|---|
| grant `/tmp` r, read `/tmp/foo` | allowed | **refused** (`realpath("/tmp")` fails, #1557) |
| grant r, write inside the grant | refused | refused |
| read `/etc/passwd`, `/tmpx/foo`, a sibling outside the grant | refused | refused |
| `<grant>/../outside` | refused | refused |
| dangling or outside symlink under a grant | refused | refused |

Every deny assertion holds under both toolchains. The 5.1.0 difference fails
closed: a grant of a path that does not resolve allows nothing. Not a
security regression.

### 3.2 Symlink containment (`hl_cap_fs_validate`)

| Link inside the root pointing at | 4.0.2 | 5.1.0 |
|---|---|---|
| an existing directory outside the root (component or leaf) | refused | refused |
| `/tmp` | refused (exists) | **accepted** (`/tmp` dangles under 5.1.0) |
| a nonexistent absolute path (component or leaf) | **accepted** | **accepted** |
| a nonexistent relative path escaping the root | **accepted** | **accepted** |
| `.` (inside) | accepted | accepted |

`hl_cap_fs_validate` checks only the deepest ancestor `realpath` can
resolve, so it accepts a dangling in-root symlink whose target is outside
the root. This also reproduces on native macOS, so it is **pre-existing and
toolchain-independent**. 5.1.0 only made the test's own link dangle. The
documented contract (`include/hull/cap/fs.h`: "path-traversal +
symlink-escape check") is not met by the shared validator.

Reachability today: it has two callers. `blob.init` (`cap/blob.c:161`) adds
`root_has_symlink` and `db.open` (`cap/db_dynamic.c:239`) adds
`hl_db_path_has_symlink`. Both refuse any symlink component, and on edge
`lstat` reports `S_ISLNK` for dangling and live links under both toolchains.
No reachable escape was found. Per the review direction, the callers' checks
do not justify leaving the shared validator's contract wrong.

**Proposed correction boundary (not implemented):** fix the validator itself,
in a PR of its own, independent of #1375's cosmocc items. Any symlink
component in the part being validated must resolve inside the root. A link
whose target does not resolve is refused (`symlink_escape`). This matches what
both callers already enforce, so they keep their checks. The existing test
stays as written, with dangling-absolute, dangling-relative and leaf cases
added.

### 3.3 Database file access refusal (hosted runner only)

`hl_cap_db.database_file_reads_are_refused` passes on edge under both
toolchains and fails on the hosted runner under 5.1.0 (`test_db.c:1951`).
One `hit_b` statement got `0` (not refused) from
`hl_cap_db_sql_reaches_db_files`. The log does not name which; the
filesystem-dependent candidates are `read_blob('~/x*')` and
`read_blob('/*')`. That predicate guards DuckDB, which is native-only and
absent from every cosmo build, so it cannot be reached on Windows today. It is
still a predicate contract failure and stays open. See §5.

## 4. Process identity

Upstream source, cosmopolitan tags 4.0.2 and 5.1.0
(`libc/intrin/getpid.c`, `libc/runtime/winmain.greg.c`,
`libc/intrin/sigproc.c`, `libc/proc/kill-nt.c`):

- **4.0.2:** on Windows `getpid()` is `GetCurrentProcessId()` unless the
  parent passed `_COSMO_PID`.
- **5.1.0:** `getpid()` is `__get_pib()->pid`. A process not given
  `_COSMO_PID` by a cosmo parent gets `__generate_pid()`: a random value in
  `(0x10000, 0x100000)`, reserved by creating
  `C:\ProgramData\cosmo\sig\<pid >> 11>\<pid>.pid`. It is a Cosmopolitan
  process identity, distinct from the Win32 process id.
- **5.1.0 `kill(pid, 0)`:** returns 0 if the cosmo signal file for `pid` can
  be opened (the source comments that this does not prove the process
  exists). Otherwise it looks for a child handle, then
  `OpenProcess(pid)` as a Win32 id.

Measured on edge (`repro/process_identity.c`, `repro/process_identity.sh`):

| | 4.0.2 | 5.1.0 |
|---|---|---|
| `getpid()` vs `GetCurrentProcessId()` | equal | different (e.g. 1039808 vs 15276) |
| `posix_spawn` / `fork` child pid as seen by the parent | Win32 id | cosmo pid |
| reaped child: `kill(pid, 0)` | `-1` (`ENOMEM`) | `-1` `ESRCH` |
| `OpenProcess(getpid())` on self | ok, `STILL_ACTIVE` | fails, error 87 |
| unrelated live cosmo process, by its `getpid()` | `kill` 0, `OpenProcess` ok | `kill` 0, `OpenProcess` **fails** |
| same process after `taskkill /F` | `kill` **0** | `kill` **0**: its `.pid` file is left behind (292 stale files on edge) |

Hull's `hl_host_pid_alive` uses `OpenProcess` on Windows because 4.0.x
`kill(pid, 0)` was not inert there. It is passed `getpid()` values recorded by
another Hull process: dev-session records (`agent/session.c`,
`commands/agent.c`), the dev-session prune (`commands/dev.c`) and the tools
install lock (`commands/tools.c`). Under 5.1.0 those values are cosmo pids, so:

- A live process reads as dead. The agent refuses a live dev session (fails
  closed). The prune can delete a **live** session's key record, and the
  tools lock can be taken over by a second installer.
- A cosmo pid that happens to equal a live Win32 id reads as alive.
- `kill(pid, 0)` cannot replace it: it reports a hard-killed process alive
  while its signal file remains.

**Supported platform contract (proposed):** a Hull process identity on Windows
is the Cosmopolitan pid. It is valid for `waitpid` / `kill` of the process's
own children. It is not a Win32 id, and no Cosmopolitan API maps one to the
other. Cross-process liveness of an unrelated process cannot be answered from
a cosmo pid alone.

**Proposed correction boundary (not implemented):** change the lifecycle
abstraction, not each caller. A record that must be checked for liveness by
another process stores an identity pair `{cosmo pid, Win32 pid, Win32 process
creation time}` from one `shared/host` call. Liveness is then
`OpenProcess(win32) + GetProcessTimes` matching the creation time, which also
closes pid reuse. Non-Windows hosts keep `kill(pid, 0)`. The four callers
change only their record format, through one helper, and old records are read
as unknown (fail closed).

The stale-signal-file `kill(pid, 0)` result is reported upstream as
jart/cosmopolitan#1562, with the standalone reproducer
`repro/stale_pid_upstream.c` (`evidence/stale_pid_upstream.out`). The report
states only what was observed.

## 5. Hosted-runner-only failures

Hosted run `51943732533` (`windows-2025-vs2026`, image 20261213.340.1,
Windows Server 2025 10.0.26100). Evidence: `evidence/hosted-runner-logs.tar.xz`
(the failed-step log and every `unit-*.log`). Hosted main (`51952825005`) stops
at the toolchain probe that #1373 fixes, so the hosted test results come from
the #1373 branch, whose `src/` is identical.

| Test | Hosted | Edge (single volume) | Status |
|---|---|---|---|
| `hl_cap_blob.track_access_false_preserves_atime` | fail (O_NOATIME open) | skip | explained by §2 |
| `host.path_covers_home_sub` | `hl_host_path_covers_home("/", ".hull")` = 0 | pass | **explained: second volume, pre-existing** |
| `hl_cap_db.database_file_reads_are_refused` | `read_blob('/*')` not refused | pass | **explained: second volume, pre-existing** |

### 5.1 Diagnostic job on the hosted runner

Branch `diag/windows-hosted-volume`, run `52030661073`. It changes no `src/`:
the two tests carry DIAG prints, and the job adds probes
(`.github/diag/`). Evidence: `evidence/hosted-diagnostic/`.

- **Layout** (`layout.txt`): two NTFS volumes. `C:` is the system drive and
  holds `USERPROFILE` and `TEMP`. `D:` holds the workspace (`D:\a\hull\hull`)
  and `RUNNER_TEMP`. Under the MSYS2 shell the tests run in, `HOME` and `TMP`
  are on `D:` (`/D/a/_temp/msys64/...`). `DisableLastAccess = 3` (system
  managed, last-access updates disabled).
- **Resolution** (`resolution.txt`): in Hull's 5.1.0 build, `realpath("/")`
  answers `/C`, the system drive's root. That is the 5.x model, spelled
  drive-qualified by Hull's own `cosmo_path.h` wrapper (#1372). So `/` does
  not cover a path on `D:`:
  - `hl_host_path_covers_home("/", ".hull")` is 0 when the home is on `D:`;
  - the DuckDB file-reach predicate does not refuse `read_blob('/*')` when the
    database directory is on `D:`.
- **What it depends on:** four runs on the same runner, with the working
  directory and HOME/TMP each on `C:` or `D:`. Both tests pass whenever
  HOME/TMP are on `C:` and fail whenever they are on `D:`, wherever the
  working directory is.

### 5.2 Reproduction on edge with a real second volume

A 2 GiB VHDX attached as `V:` (NTFS; `harness/attach_second_volume.ps1`) and
`harness/second_volume_run.sh`. Evidence: `evidence/edge-second-volume.out`.

| Toolchain | HOME/TMP on `C:` | HOME/TMP on `V:` |
|---|---|---|
| cosmocc 4.0.2 | both pass | both fail as on the hosted runner |
| cosmocc 5.1.0 | both pass | both fail as on the hosted runner |

**Classification:** a pre-existing Hull assumption that the root `/` is an
ancestor of every path. It is toolchain-independent, not a cosmocc 5.1.0
regression, and seen only with the home or temp on a non-system volume. The
earlier hosted runs never reached this step (#1375 summary).

**Reachability:** every production caller (`fs_policy.c`, `cache_dir.c`,
`sandbox.c`, `sandbox_tool.c`, `serve.c`, `exec_broker.c`, `exec_child.c`)
refuses `/` and a bare drive root itself, through `strcmp(…, "/")` or
`hl_host_path_too_broad`, whose bare-drive rule catches `/C`. So
`HULL_CACHE_DIR=/`, a `/` grant and a `/` app directory are still refused
with the home on another volume. The DuckDB predicate is not reachable on
Windows: DuckDB is native-only and no cosmo build contains it. No reachable
violation.

**Proposed correction boundary (not implemented):** one shared host rule,
"a filesystem root covers every path". On Windows that includes the lexical
`/` and a bare drive's root. It is used by `host_rp_covers`
(`shared/host.c`) and by the DuckDB glob-reach check
(`hl_cap_db_sql_reaches_db_files`, `cap/db_common.c`), so the two predicates agree with the callers'
own refusals. One PR, separate from the cosmocc migration items; both tests
stay as written.

### 5.3 Access time on the hosted runner

`evidence/hosted-diagnostic/atime.txt`: with last-access updates disabled
(`DisableLastAccess = 3`), no access (path `stat`, descriptor read, the blob
reader's flags) moves the Windows last-access time on `C:` or `D:`. The
runner therefore cannot show the stat side effect (#1376). It also cannot
qualify a host where reads move the access time.

## 6. Status

| Item | Status |
|---|---|
| Confirmed security-contract violation reachable through Hull | none found |
| Shared validator contract (§3.2) | violated, pre-existing; fixed on `fix/fs-validate-dangling-symlink` |
| O_NOATIME (§2) | fixed on `fix/blob-noatime-capability` |
| Process identity (§4) | fixed on `fix/process-identity`; upstream jart/cosmopolitan#1562 |
| `stat()` access-time side effect | tracked separately, #1376 |
| Hosted-only failures (§5) | explained: pre-existing second-volume dependency; correction proposed, not implemented |
| Revert of cosmocc 5.1.0 | not indicated by the evidence |
| Windows qualification gate | red |
