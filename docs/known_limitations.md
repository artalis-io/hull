# Known Limitations

All limits are defined in `include/hull/utils/limits.h` and can be overridden at compile time via `-D`.

## Module System

| Limit | Value | Define | Rationale |
|-------|-------|--------|-----------|
| Max module path length | 4096 bytes | `HL_MODULE_PATH_MAX` | Matches `PATH_MAX` on most POSIX systems |
| Max module file size | 10 MB | `HL_MODULE_MAX_SIZE` | Prevents OOM from pathological files; 10 MB is far above any reasonable module |

## HTTP / Body

| Limit | Value | Define | Rationale |
|-------|-------|--------|-----------|
| Request body max size | 1 MB | `HL_BODY_MAX_SIZE` | Default buffer reader limit; large uploads should use streaming |
| Query string buffer | 4096 bytes | `HL_QUERY_BUF_SIZE` | Query strings exceeding this are truncated during parsing |
| Route param name | 256 bytes | `HL_PARAM_NAME_MAX` | Param names (`:id`, `:slug`) are copied into a fixed buffer |

## Server Defaults

| Limit | Value | Define | Rationale |
|-------|-------|--------|-----------|
| Max routes | 256 | `HL_MAX_ROUTES` | Static route allocation array; increase if app has more routes |
| Default port | 3000 | `HL_DEFAULT_PORT` | Convention for development servers |
| Default max connections | 256 | `HL_DEFAULT_MAX_CONN` | Keel connection pool size |
| Default read timeout | 30 s | `HL_DEFAULT_READ_TIMEOUT_MS` | Idle connection timeout |
| Outbound HTTP timeout | 30 s (max 10 min `http.async.*`, 60 s sync) | `HL_HTTP_DEFAULT_TIMEOUT_MS` | One deadline for the whole request; manifest `http.timeout_ms` / per-call `timeout_ms` change it (`hull/limits/http.h`) |

## Runtime state under `$HOME`: one host, one pid namespace

Hull keeps per-user runtime state that names a process: `hull dev --agent`
session records (`$HOME/.hull/dev-sessions/<pid>`) and `hull tools install`
staging directories (`$HOME/.hull/tools/<name>.tmp.<id>`). Each records a
process identity - the platform pid, the kernel's id and its creation time
(`HlProcId`, `include/hull/shared/host.h`) - and is checked for liveness by
other Hull processes, which act only on the outcome:

| Outcome | When | Effect |
|---|---|---|
| alive | the id names a running process created at the recorded time | a dev session is verified |
| dead | the id is conclusively absent here, or names a process created at another time | the record or staging directory may be removed |
| unknown | a malformed id, an id that exists with no start time to compare, a permission failure, a probe that cannot answer, an out-of-range id, a record with no Win32 id on Windows | nothing is verified, nothing is removed |

**Requirement:** one host and one pid namespace per `$HOME`. The record
carries no host, boot or namespace identity, so these checks are only
meaningful in the execution environment that wrote it. With `$HOME` shared
across hosts (an NFS home), or bind-mounted into containers that have their
own pid namespace, a live record from another environment can read as dead
and be removed, and `hull agent` there stops verifying its session. Linux
start times count from boot, so a pid reused after a reboot with the same start
tick could read alive. Linux time namespaces sharing the pid namespace are
handled: a reader takes its own time-namespace boottime offset off every start
time it reads, so a record compares the same from each of them. A start it cannot
place reads unknown: an offset it cannot read exactly, a namespace switch still
pending (`unshare(CLONE_NEWTIME)` before the fork; before Linux 6.0 also after an
exec, so a command run by `unshare --time` without `--fork` reads every record
unknown there), or a process older than the
reader's namespace's boot, whose start the kernel reports wrapped. Shared runtime state across such environments is not
supported; give each host or container its own `$HOME` (or at least its own
`$HOME/.hull`). Tracked in #1380: persisted process identity across hosts, boots and
pid namespaces.

**Legacy records** (written before #1375, with no start time):
- never read alive: an older `hull dev` session is not verified by a newer
  `hull agent`; restart it;
- removed only when their pid is conclusively absent on this host (POSIX);
- on Windows kept for good: a bare pid there may be a Cosmopolitan or a Win32
  id. Hull does not age them out; remove `$HOME/.hull/dev-sessions/*` or a
  stale `*.tmp.*` / `*.old.*` by hand once no `hull` process is running.

On a host with no process start-time source (native BSDs, a cosmo APE on
macOS or a BSD) every record has start 0: a running process reads unknown,
so `hull agent` does not verify a `hull dev --agent` session there and falls
back to standalone analysis.

## Crypto

| Limit | Value | Define | Rationale |
|-------|-------|--------|-----------|
| crypto.random() max bytes | 65536 | `HL_RANDOM_MAX_BYTES` | Prevents accidental multi-MB allocations |
| PBKDF2 iterations | 100000 | `HL_PBKDF2_ITERATIONS` | OWASP minimum recommendation for PBKDF2-HMAC-SHA256 |

## Runtime Memory

| Limit | Value | Define | Rationale |
|-------|-------|--------|-----------|
| Lua heap limit | 64 MB | `HL_LUA_DEFAULT_HEAP` | Custom allocator refuses allocations above this |
| JS heap limit | 64 MB | `HL_JS_DEFAULT_HEAP` | QuickJS `JS_SetMemoryLimit` |
| JS stack limit | 1 MB | `HL_JS_DEFAULT_STACK` | QuickJS `JS_SetMaxStackSize` |
| JS GC threshold | 256 KB | `HL_JS_GC_THRESHOLD` | Bytes allocated before cycle GC triggers |

## Sandbox (pledge) + outbound HTTPS on modern Linux

**Resolved.** On Linux glibc ≥ 2.32 (Ubuntu 22.04+, Debian 12+, RHEL 9+), `getaddrinfo()` uses `sendmmsg(2)` / `recvmmsg(2)` for batched A + AAAA DNS queries, plus `AF_UNIX` (systemd-resolved / nscd IPC) and `AF_NETLINK` (interface enumeration) sockets. The bundled jart/pledge polyfill's pledge promises:

- `sandbox.c` adds `dns`, `netlink`, and `unix` promises when the manifest declares outbound `hosts` (Linux + Cosmo only)
- `vendor/pledge/libc/calls/pledge-linux.c` `kPledgeDns[]` extended to include `__NR_sendmsg`, `__NR_sendmmsg`, `__NR_recvmsg`, `__NR_recvmmsg` (the scatter/gather and batched variants used by modern glibc)

`http.fetch("https://...")` to external hosts now works under the default sandbox on Linux/Cosmo/macOS without `--no-sandbox`. Verified by `e2e_ca_bundle.sh` (real HTTPS handshake to `example.com` with sandbox active).
