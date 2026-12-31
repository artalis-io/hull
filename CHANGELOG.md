# Changelog

All notable changes to Hull are documented here. Format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); Hull adheres
to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) on the
public surface (`hull` CLI flags, embedded stdlib API, manifest schema,
release-artifact layout).

## [Unreleased]

### Added
- **`hull build` warns when a cosmo app is linked with an unqualified cosmocc.** A cosmo app build
  links the runtime this hull embeds, which was built and qualified with cosmocc 5.1.0, using
  whatever cosmocc the user has. `hull build` now identifies that cosmocc the way the Makefile
  does: its tree's two `libcosmo.a` archives and the GCC version the driver reports, checked
  against the identities in `mk/toolchain.mk`. Any other cosmocc gets a warning naming the tree.
  The warning says it concerns the app's toolchain, not Hull's runtime. It never refuses the
  build, and `HL_TOOLCHAIN_EXPERIMENT` plays no part. Continuing does not mean the app will
  link or work: with cosmocc 4.0.2 the link fails (`undefined reference to __tls_foreign`), and
  other toolchains have not been tried. See docs/cosmocc_toolchain_policy.md, "App builds".

### Changed
- **A cosmo build refuses an unqualified cosmocc.** `mk/toolchain.mk` is now the one place the
  qualified toolchain is recorded (cosmocc 5.1.0: version, zip SHA-256, GCC version and the SHA-256
  of its two `libcosmo.a` archives). When `CC` is a cosmo driver, the Makefile identifies the
  driver's tree before anything compiles and stops on any other one, 4.0.2 (now a historical
  differential-testing reference only) and later 5.x releases included. 5.0.0 reports the same GCC
  16.2.0 as 5.1.0; the archives tell them apart. `HL_TOOLCHAIN_EXPERIMENT="<reason>"` builds with
  another toolchain on purpose: the build warns, `hull version` / `hull doctor` (text and `--json`,
  new `toolchain_status` / `toolchain` fields) report it UNQUALIFIED, and `release.yml` refuses the
  stamped artifacts. `make check-toolchain-pins` keeps the workflow and container copies of the pin
  in sync. A build tree that changes toolchain (the same `CC=cosmocc` finding another tree on
  `PATH`) is rebuilt from scratch, so a binary never mixes one toolchain's objects with another's
  stamp. See docs/cosmocc_toolchain_policy.md.
- **Cosmopolitan builds use cosmocc 5.1.0** (from 4.0.2): GCC 16.2 and LLVM 23. This affects only
  cosmo builds, in the Makefile (`make fetch-cosmocc`), the reproducible build container, the
  release's `hull-cosmocc` bundle, and the Windows and probe workflows. Every pin is SHA-256
  `5b315854...`, published by the GitHub release and served the same from cosmo.zip. These 5.x
  changes reached Hull:
  - The per-architecture archivers were renamed from `x86_64-unknown-cosmo-ar` /
    `aarch64-unknown-cosmo-ar` to `x86_64-linux-cosmo-ar` / `aarch64-linux-cosmo-ar`. Hull's
    `platform-cosmo` passes and the fat `libhull.a` use the new names. For a `CC=cosmocc` build,
    Keel's fat-archive rule still names the old ones and Keel is vendored unchanged, so
    `mk/vendor/keel.mk` puts two wrappers under the old names on that sub-make's PATH.
  - `closefrom()` now returns `void` and is declared only under `_COSMO_SOURCE`. On a cosmo build,
    the helper-process code (`shared/child_channel.c`) now calls `close_range()`, which still
    reports failure. When that fails it runs cosmo's `closefrom()`, then the bounded loop it used
    before. cosmo's own fallback stops at the soft `RLIMIT_NOFILE`, which would let descriptors
    above it reach the child (audit 50).
  - With cosmocc 5.0.0 and 5.1.0 on Windows, an x86_64 assembly file compiled through the
    driver goes through `tlscc` and writes no valid object, exiting with an arbitrary status and
    no message (jart/cosmopolitan#1560). gcc without `tlscc`, and `as` run directly, work. On
    cosmo builds, WAMR's native-call stub is now preprocessed by the
    driver (`-E`) and assembled by calling `x86_64-linux-cosmo-as` / `aarch64-linux-cosmo-as`
    with the flags the drivers pass. It is the only assembly file Hull builds.
  - On Windows, 5.x makes `/` the system drive's root: `getcwd()` and `realpath()` of a relative
    path answer `/msys64/x`, where the environment (HOME, TEMP, PATH) and 4.0.2 say `/C/msys64/x`.
    `realpath()` also refuses `C:/x` and reads `C:\x` as a relative name, though `open()` takes
    both. Hull compares canonical paths in its tool and fs grants, so a Windows `hull build`
    found no source next to `app.lua`, and the TypeScript pipeline could not make its temp
    directory. Every cosmo-built file now force-includes `include/hull/shared/cosmo_path.h`:
    inline `realpath()` / `getcwd()` wrappers that, on a Windows host only, take the DOS
    spellings and answer the drive-qualified `/C/...` form. 5.x also reads `/tmp` as `C:\tmp`,
    which does not exist (4.0.2 mapped it to the Windows temp directory), so the build
    pipeline's generation file now goes under `$TMPDIR`, `$TEMP` or `$TMP` (a `C:/` value
    counts) before `/tmp`.
  - On x86_64, 5.x rewrites every thread-local load into a call to a libcosmo helper
    (`__get_tls_<reg>`) that changes the CPU flags, while GCC still treats the load as leaving
    them alone. A branch the compiler scheduled across one went the wrong way
    (jart/cosmopolitan#1558). In Hull this hit the fs charge and the JS binding dispatcher, so on
    Windows every `fs.*` and `blob.*` call failed as over its instruction budget. Cosmo builds now
    link `src/hull/shared/cosmo_tls_flags.c`: the same helpers, saving and restoring the flags,
    which replace libcosmo's in the hull binary, the platform archives and every app linked
    against them. The cosmo CI job checks the linked binary with
    `scripts/check_cosmo_tls_flags.sh`, which also reports once the toolchain's own helpers are
    safe and the override can go.
  - On Windows, a 5.x program passes its descriptor table to a child in `_COSMO_FDS_V2`. The
    bundled busybox is not a cosmo program and passes the variable on, so the cosmo programs the
    cosmocc driver runs under busybox used hull's descriptors instead of their own. The driver's
    `out2=$(mktemper)` came back empty, and every `hull build` failed with "can't create :
    nonexistent directory". The busybox command that runs the driver now unsets `_COSMO_FDS_V2`
    and `_COSMO_FDS` first (jart/cosmopolitan#1559).
  - The release's trimmed `hull-cosmocc` bundle also drops 5.x's new `lib/tinylinux/` variant.
    Its objects are symlinks into the dropped `optlinux/`, and the trim refuses a dangling link.
    The bundle is 421 MB, from 1372 MB extracted.
- **Keel is pinned to main snapshot `4de163fa`** (from `82cc487d`), a signed commit the Keel
  maintainer qualified for Hull. It carries the fixes that were on Keel main but not on the old pin,
  among them the body-copy use-after-free fixed in Keel 3.6.5 (GHSA-569v) and the driving-frame
  `kl_async_suspend` fix of 3.6.2. What Hull meets with it:
  - Keel's configured allocation alignment: the build asks Keel for `KL_ALLOC_ALIGNMENT` once per
    `make`, passes it to every file that includes a Keel header (pure-compute builds, fuzzers and
    cppcheck included), checks `libkeel.a` was built with the same value, and rebuilds every object
    when the value changes.
  - The server body limit now bounds every route, streaming multipart ones too. After routes are
    wired Hull raises it (`kl_http_server_set_max_body_size`) to the largest multipart route total
    when that is larger than `--body-max-size`, and logs the raise (at most 4 GiB; past it a
    startup WARN says larger uploads get 413). Buffered routes stay under `--body-max-size` (and
    1 MB) through their own reader cap, whatever the raised limit, and `app.sse` routes now refuse
    a request body (413).
  - A failed event-watcher registration fails or drops what it watched (a network stream, the exec
    broker), since on kqueue only closing the fd clears what the failed add left. A failed first
    watch of the exec broker leaves `exec.run` failing until the process restarts.
  - The in-process test fixtures initialise their `KlHttpResponse`; Keel treats a zeroed one as
    released.

  Known limits on this snapshot: when a multipart route raised the limit, a body sent to a path
  with no reader (a 404, a WebSocket upgrade path, a middleware-only path) is read and discarded up
  to the raised limit before its answer; on macOS, a failed registration of the interrupt pipe followed by
  a signal makes the loop spin until exit (Keel's failed-add correction is next on its main).
### Fixed
- **Blob reads with `track_access = false` work again on Windows (#1375).** cosmocc 5.1.0 defines
  `O_NOATIME` on every host (4.0.2 defined it as 0), and Windows `open()` refuses it with `EINVAL`,
  so every such read failed and sealed code caches always missed. The flag now comes from one
  capability, `hl_fs_open_noatime_flag()`: requested only on a Linux kernel (native, or a cosmo APE
  on Linux), and the `EPERM` fallback runs only when it was requested. There is no `EINVAL`
  fallback and no access-time restoration. `docs/blob.md` says what each host can and cannot
  guarantee: Linux may ignore the flag on NFS and some FUSE filesystems, and macOS, the BSDs and
  Windows have no such flag (on Windows a path `stat()` itself can move the access time, #1376).
- **Build flags reach Keel under GNU make 4.4 dry runs and on Windows LTO / CFI requests.**
  - The Windows source build's toolchain probe had failed every night since the Keel `4de163fa`
    pin (#1327). It ran `make -n` with the default `CC`, which the runner does not have. Keel
    now stops at parse time when it cannot classify a compiler's allocator, so the dry run exited
    2 with no compile line, and the step discarded stderr. The probe now runs the shared
    `check-keel-flags` gate with the job's own `CC=cosmocc AR=...`. That gate reports make's
    error when make fails.
  - The same dry run showed a real defect. GNU make 4.4 exports `MAKEFLAGS` to `$(shell)`, so the
    parse-time Keel alignment query in `mk/vendor/keel.mk` inherited the outer `-n` (also `-t` /
    `-q`) and the outer command-line variables. Under `make -n` the query was dry-run, Hull
    read no `KL_ALLOC_ALIGNMENT`, and every Hull TU that includes Keel lost the alignment
    flags. The query now runs with `MAKEFLAGS`, `GNUMAKEFLAGS` and `MFLAGS` cleared. GNU make
    4.3 and Apple's 3.81 were not affected.
  - Clearing those keeps what the operator chose. The query is still given `CC`, plus Keel's
    `KEEL_ALLOC_ALIGNMENT` / `KEEL_ALLOC_GUARANTEE` (from the command line or the environment)
    and `KEEL_ALLOC_GEN_ROOT` (from the command line, as Keel requires).
    - Before, `make KEEL_ALLOC_ALIGNMENT=4` compiled libkeel.a with 4 and Hull's TUs with 8 on
      GNU make 4.3 and 3.81, which do not pass command-line variables to `$(shell)`. GNU make
      4.4.1 does, through the environment (measured).
    - Under GNU make 4.4 a `make -n` now really runs the query, as 4.3 and 3.81 always did. It
      writes Keel's gitignored `vendor/keel/build/alloc_config/<n>/`; Hull's own `build/` stays
      untouched.
  - The tree guard also treats `-q` and `-t` as runs that build nothing. Its parse-time purge had
    fired under `-q`, so the new `check-cc-probe`'s first version deleted a developer's build.
  - Hull's LTO and CFI probes trusted the compiler's exit status on a program read from
    stdin. On Windows, cosmocc under MSYS2 exits 0 and compiles nothing from stdin, so
    `-flto=thin` was found "supported". `HL_ENABLE_LTO=1` and `HL_ENABLE_CFI=1` then stopped the
    build at parse time in Keel's allocator classification, where every other host degrades
    to no LTO with a warning. The probes (`hl_cc_accepts`) now compile a file and accept a
    flag only when the object was written.
    - Each probe gets a fresh `mktemp -d` directory. With none it accepts nothing; there is no
      fixed fallback path.
    - A relative `CC` is made absolute first, and a multi-word `CC` is passed as given.
  - Default builds on Linux, macOS and Windows, and default cosmo builds on Linux and macOS,
    were not affected. Two real builds were: `make KEEL_ALLOC_ALIGNMENT=4` (or `_GUARANTEE`) on
    GNU make 4.3 / 3.81, and `HL_ENABLE_LTO=1` / `HL_ENABLE_CFI=1` on Windows, both above.
- **`hull build` no longer runs out of memory on a few MiB of embedded files.** A build through
  the C compiler (any `--with` feature such as `postgres` or `mysql`, a cosmo build, or
  `--compiler`) wrote the app registry's C source by formatting every embedded byte as `0x..`
  text in Lua: ~24 bytes of the build tool's 64 MB heap per embedded byte, so static files,
  templates and modules past ~2 MiB in total failed with `hull.build: not enough memory`. The
  source is now streamed to the file in C (`tool.write_app_registry_c`), and the default
  (compiler-free) path writes its object to the file in C instead of returning it as a second
  in-heap copy, which had capped it at ~30 MB. Both paths build a 40 MiB embedded file. An empty
  embedded file is now an explicit zero-length entry rather than an empty C initializer.
  `tests/e2e_compiler_free.sh` builds a 5 MiB static file both ways and checks the served bytes.
- **`hull agent validate` checks files with imports, and TypeScript.** QuickJS resolves every
  imported module even for a compile-only check, and validate's runtime had no module loader, so
  any JavaScript file with an `import` - every app - failed with "could not load module". Each
  import now resolves to an empty module, so the file is checked in isolation (its syntax, not
  its imports' exports). `.ts` and `.mts` files, refused before as an unknown extension, are erased
  by the same TypeScript frontend as `hull agent inspect` and then checked as JavaScript, with the
  sandbox pattern scan; a construct the erasure refuses, or a syntax error, fails with its line and
  column in the TypeScript file. The MCP `hull_validate` tool gets the same. A build without the
  JavaScript frontend answers that TypeScript needs it.
- **Process liveness checks record and compare a process identity (#1375).** Under cosmocc 5.1.0
  on Windows `getpid()` is a Cosmopolitan pid, not the Win32 id, and `kill(pid, 0)` reported a
  terminated process alive. `shared/host.c` now owns one identity (`HlProcId`: the platform pid,
  the kernel's id and its creation time - Windows `GetProcessTimes`, Linux `/proc` start ticks,
  macOS `sysctl`) and three outcomes: alive, dead, unknown. Unknown never authorises cleanup. The
  `hull dev --agent` session record (`$HOME/.hull/dev-sessions/<pid>`) and the `hull tools
  install` staging names carry the identity; where a start time is recorded, a reused pid reads
  dead, not alive.
  - An id that exists but has no start time to compare reads unknown, never alive: a record
    written by an earlier version, and every record on a host with no start-time source (native
    BSDs, a cosmo APE on macOS or a BSD, where `kill(pid, 0)` had decided). So an older `hull dev`
    session is not verified by this `hull agent` (restart it), and an older `hull agent` does not
    verify a session this `hull dev` started. A legacy record is removed only when its pid is
    conclusively absent on this host; on Windows it names no Win32 id and is kept (not aged out).
  - Requirement: one host and one pid namespace per `$HOME`. A record carries no host, boot or
    namespace identity, so with a home shared across hosts or containers another environment's
    live record can read as dead. Shared runtime state across such environments is not supported
    (`docs/known_limitations.md`; #1380). In Linux time namespaces sharing the pid namespace,
    each reader takes its own boottime offset off what `/proc` reports; a start it cannot place
    (an unreadable offset, a pending namespace switch, a wrapped value) reads unknown.

### Security
- **`hl_cap_fs_validate` refuses every dangling symbolic link, and any link resolving outside the root.**
  `realpath()` of a dangling link fails, and the ancestor check stepped past it, so an in-root
  link to a missing outside path passed. The validator now walks each existing component with
  `lstat` and refuses a link that is dangling or resolves outside the root, and a component it
  cannot inspect. Both callers (`blob.init`, `db.open`) already refused any link component, so no
  reachable escape was found. Present under cosmocc 4.0.2 and natively; found by #1375.
- **The DuckDB scanners charge their glob lookups before making them (#1375).** In the
  file-access checks of DuckDB SQL, the `realpath` of a glob's directory part against the database's
  directory (`fv_glob_reaches`, reached for a COPY target and a file-function argument under either
  file policy, and for a replacement-scan literal in mode B) and the walk's directory opens
  (`fv_dir_has_symlink`) ran uncharged. Every other lookup on that path is charged
  `HL_WORK_FS_LOOKUP_UNITS` first. A run whose budget had tripped still resolved them, and a
  counting binding did not see them. Both are charged now, and a stop refuses the statement.
  Verdicts with budget to spare are unchanged.
- **The macOS Hardened Runtime check reads `CS_RUNTIME`.** The sandbox's W^X check
  (`hl_macos_hardened_runtime_active`) tested `CS_HARD` (0x100), which `codesign -o hard` sets
  without the Hardened Runtime: measured, an ad-hoc `-o hard` signature reads CS_HARD=1
  CS_RUNTIME=0, so such a binary passed as hardened. The check was dormant (its refusing branch
  needs `HL_RELEASE_BUILD`, which no build defines). The sandbox and the security receipt now ask
  one predicate, `hl_posture_macos_hardened_runtime` (`CS_RUNTIME`, 0x10000). Test: copies of the
  test binary re-signed `-o runtime`, `-o hard` and plain ad-hoc report 1, 0, 0.

- **The cache seal keys are excluded from core dumps (H3).** The two keys that seal the code
  caches (`~/.hull/cache.key`, `~/.hull/tool-cache.key`) were held in a static array, sharing a
  page with other data, so the page could not be marked. They now live in a page of their own
  marked `MADV_DONTDUMP` (Linux), static storage only if that `mmap` fails. Core dumps are already
  off by default (#1288); this covers an operator who turns them back on. The manifest's secrets
  get the same treatment in their store (H9).

- **Declared secrets leave the environment (H9).** A `"$VAR"` reference was resolved with `getenv`
  at every use, so every variable in the manifest's `secrets` stayed in the process's environment
  block for its whole life. Once the manifest is known, each runner (the server, the `app.main`
  runner, the app context behind `hull test` / `hull agent`) now copies the declared secrets into a
  sealed, read-only store excluded from core dumps (`MADV_DONTDUMP` on Linux), overwrites their
  values inside the environment block and unsets them (`shared/secret_env.c`). Every resolver reads
  through `hl_secret_env_get`: `hosts` / `databases.dynamic.hosts` / `kv` (through a lookup hook in
  `host_match`), `databases.named` / `.internal`, the HTTP client's host checks, the ssh user, and `env.get`
  for a name in both lists. A failure to seal the store stops the runner. `tests/e2e_secret_env.sh`
  (`make e2e-secret-env`, in CI) checks a `"$VAR"` DSN still resolves on both runners after the
  scrub; `test_secret_env` checks the bytes are overwritten and `getenv` no longer finds them.

- **The GPU compile helper's sandbox covers every thread (H11).** Its worker initialises the GPU
  backend before it confines itself, and a driver may start threads of its own; the seccomp filter
  (`prctl`) and the Landlock domain covered only the calling thread. It now installs seccomp with
  `SECCOMP_FILTER_FLAG_TSYNC` and Landlock with `RESTRICT_SELF_TSYNC` (ABI 8+), as the server does
  (vendor/pledge patches 0003 / 0004). Where Landlock cannot reach the other threads (below ABI 8)
  or only `prctl` exists, and another thread is running, the sandbox is reported partial (the
  server warns) rather than claimed. Test: a thread the worker starts before the sandbox runs the
  home / network / io_uring probe after it (`probe_thread` hook, test builds only).

- **A module table that cannot be sealed read-only is never used (H10).** The composed stdlib
  module table and the pipeline-generation overlay decide which code the loaders run; when
  `mprotect` failed to seal either, Hull logged a warning and ran with the table writable. Both now
  fail closed, as every other seal failure already did: `hl_vfs_init_composed` /
  `hl_platform_vfs_init` return -1 and every caller (the app context, tool mode, JS manifest
  extraction, the agent's VFS listing) stops, and the overlay is not installed (the app does not
  start). The composed table's allocation and size-overflow paths, which quietly fell back to the
  base table without the composed stdlib modules, fail closed too. Unit-tested through an injected
  seal failure (`vfs_th.o`, `-DHL_VFS_TEST_HOOKS`).
- **`--linker=lld-static` makes a static PIE.** The direct `ld.lld` link (Tier B) produced a
  fixed-address static image, the one `hull build` path without ASLR (H5 had left it as a
  follow-up). It now links `-static -pie --no-dynamic-linker` with musl's `rcrt1.o`, keeping full
  RELRO, BIND_NOW and the NX stack, so the app passes the PIE hardening check like every other.
  The `libc-musl-<arch>` floor (`scripts/build_musl_floor.sh`) ships `rcrt1.o`; a floor without
  it is refused with the fix named (reinstall it, or `HULL_LIBC_DIR` at a musl-dev `/usr/lib`).
  `tests/e2e_musl.sh` asserts the PIE, the four hardening checks and the refusal.
- **CET / BTI is a required release check.** `scripts/check_hardening.sh` under
  `HULL_REQUIRE_CET_BTI=1` fails a Linux ELF whose GNU property note lacks IBT + SHSTK (x86-64) or
  BTI + PAC (aarch64); it used to warn, and accepted either bit alone. CI's build matrix (gcc,
  clang, aarch64) and the release build set it, so an unmarked object - which the linker turns
  into an unmarked binary - fails the build instead of shipping. Local `make check-hardening`
  still only warns. On aarch64 the PAC instructions (`paciasp` in at least a quarter of the
  functions) are required, and the BTI + PAC note only where the C library's startup files are
  marked: Ubuntu 24.04 arm64's glibc is not, so no executable linked there can carry the note
  (the check warns and names `Scrt1.o`).
- **The generated registries are hardened.** The stdlib / types / plugin / toolchain registries,
  `app_entries_default.o` and the platform canary were compiled `$(HL_OPT) -w` only (no stack
  protector, no PIE, no branch protection); they now take `VENDOR_HARDEN`, and
  `check-vendor-hardening` checks every generated source under `build/` too. On aarch64 they were
  the Hull-built objects without the BTI / PAC note (found by the ARM64 qualification).

- **The app's own objects carry the CET / BTI marking.** The linker ANDs the GNU property note
  over every input, so with the platform archive marked (CET on x86-64, BTI + PAC on aarch64) one
  unmarked object dropped the note from the whole app. `hull build --compiler=system` now compiles
  `app_registry.c` with `-fcf-protection=full` (x86-64) / `-mbranch-protection=standard`
  (aarch64), and the zig cross path its `app_main.o` / `app_feature_registry.o` the same way for
  the target arch; the default compiler-free path already emits the note (`obj_emit`).
  `tests/e2e_app_link_hardening.sh` now builds through a `cc` that does not mark by default and
  checks the app's note matches hull's.

- **Hull and `hull build` apps carry the CET / BTI markings on Linux.** The linker ANDs the GNU
  property note over every object it links, and two objects lacked it: WAMR's hand-written
  `invokeNative` assembly and the `app_registry.o` Hull writes itself - so no shipped Linux binary
  was marked IBT + SHSTK (x86-64) or BTI / PAC (arm64). WAMR patch 0010 adds an `endbr64` (x86-64),
  or `bti c` and return-address signing (arm64), and the note when the build asks for it; Hull
  now preprocesses those `.s` files, whose `#if` lines were being read as comments. `app_registry.o`
  declares the features (it holds data only). On x86-64 Linux `hull` and a built app now read
  `x86 feature: IBT, SHSTK`.

- **Vendored C is compiled with the same hardening as Hull's own.** QuickJS, Lua, SQLite, mbedTLS,
  WAMR, the pledge polyfill and the smaller vendored libraries (and Keel's llhttp / miniz) were
  built `-O2 -w` only - no stack protector, no FORTIFY, none of the probed flags - although most of
  the binary's text is vendored. They now get `-fstack-protector-strong -fPIE`, `_FORTIFY_SOURCE=3`
  in release builds and the probed hardening flags (stack-clash protection, zeroed auto variables
  and call-used registers, CET / BTI-PAC markers); not under cosmo or `HULL_DISABLE_HARDENING=1`.
  `make check-vendor-hardening` (in `make lint`) fails when a vendored compile line lacks the
  stack protector or FORTIFY. Measured: interpreter workloads within noise, a SQLite-heavy
  workload about 5% slower.

- **`hull build` apps are PIE with full RELRO and a non-executable stack on every Linux
  toolchain.** The app link now asks for them (`-pie -z relro -z now -z noexecstack`, and `-fPIE`
  on the compile step) on the system cc, `--linker=lld` and `--linker=zig`; `--linker=lld-static`
  gets full RELRO and a non-executable stack. Before, an app inherited the distribution cc's
  defaults: on a toolchain that does not default to them it came out non-PIE, partially RELRO and
  with an executable stack - and aborted at start, the sandbox refusing the stack's `PROT_EXEC`.
  macOS, Windows and cosmocc links are unchanged. `make e2e-app-link-hardening` links through a cc
  that defaults the other way and requires all four. The build's spawn allowlist admits
  `-Wl,-z,relro|now|noexecstack` and no other `-z` keyword.
- **Memory-deny-write-execute on Linux.** On native Linux 6.3+, phase 2 sets
  `PR_SET_MDWE(PR_MDWE_REFUSE_EXEC_GAIN)`, so the kernel itself refuses any writable-and-executable
  mapping and any `mprotect` that adds `PROT_EXEC` for the rest of the process's life, whatever the
  seccomp filter allows. Every legitimate executable mapping (the AOT preload, GPU device init) is made
  before phase 1. pledge HULL PATCH 0008 admits the `prctl` under the phase-1 filter (MDWE can only
  be set, never cleared). The `[sandbox] applied` line reports `mdwe: on` or `unsupported`.

- **Landlock scopes on Linux.** On Landlock ABI 6+ (Linux 6.12+) the sandbox now scopes abstract
  unix sockets and signals (pledge HULL PATCH 0009): the process can neither connect to an
  abstract-namespace socket created outside its domain nor signal a process outside it. With
  outbound network declared, pledge's `unix` promise had let a compromised process reach any
  abstract socket (an X11 or D-Bus one). The server signals only itself, and the command broker
  and GPU helper are outside its domain, so nothing Hull does changes. The applied line reports
  `scopes: unix+signal` (or `none`, which `--require-kernel-sandbox` accepts). Release CI requires both
  scopes wherever the kernel has them: `e2e_sandbox`, and `e2e_sandbox_gates` Gate 3, where a running
  app is refused (`EPERM`) connecting to an outside abstract socket and ended by the kernel when it
  signals an outside process, a `--no-sandbox` control doing both.
- **`--require-kernel-sandbox` (and `HULL_REQUIRE_SANDBOX=1`): refuse to start without a
  complete kernel sandbox.** A host with no kernel sandbox backend (Windows, macOS or the other
  BSDs under a cosmo APE) is refused before any app code loads; an incomplete backend (Linux
  without Landlock, threads the Landlock domain could not reach, a cosmo build with more than one
  thread) is refused at phase 2 even where `--allow-degraded-sandbox` would have allowed it; and a
  native Linux kernel whose Landlock is below ABI 4 (no TCP bind / connect refusal) is refused too.
  Combining it with `--no-sandbox` or `--allow-degraded-sandbox` is an error. Without the flag, that
  last case is now reported as a `DEGRADED` warning rather than only `bind: kernel` in the applied
  line. A built binary takes the flag bare (it only tightens).

- **Linux sandbox: no deleting outside create grants, no TCP connect without declared outbound
  network.** Landlock handled neither deletion nor TCP connect, so after the sandbox a process could
  still `unlink` / `rmdir` anything its user could, and a server whose manifest declares no outbound
  host could still open TCP connections anywhere. Deletion now needs a create grant on the
  directory (every place Hull deletes or renames already has one), and an app that declares no
  outbound network (`hosts`, a network database, KV or SSH) gets every TCP connect refused by the
  kernel (Landlock ABI 4+, Linux 6.7+). The `[sandbox] applied` line is now logged at INFO and
  reports `connect:` beside `bind:`, so the effective posture is visible without `-l debug`
  (vendor/pledge HULL PATCH 0007).

- **No core dumps of a Hull process by default.** The process holds every secret the app uses
  (`secrets`, database passwords, TLS keys, the code-cache key), and nothing kept it out of core
  files or stopped another process of the same user reading its memory. Both runners now set the
  core file size limit to 0 and, on Linux, make the process non-dumpable (`/proc/<pid>/mem` is
  root's, ptrace attach is refused) before the sandbox applies. A cosmo APE on a Linux kernel gets
  the core limit only; an APE on Windows has neither to set and does nothing. `--allow-core-dumps`
  (`--hull-allow-core-dumps` in a built binary) keeps both, for debugging.

- **Completing an asynchronous operation never resumes another request inside the caller
  (GHSA-pj47-63c3-8rq2).** When the event loop could not allocate a timer, completing an
  operation could run another request's handler inside the call that completed it, and a waiter
  on a closed `hull.ssh` connection could be freed while a timer still referred to it. The timer
  is now reserved when the operation starts waiting, so completing it needs no memory.
  Upgrading is recommended for apps that use `hull/ssh` or `http.stream`.

### Tests
- **The jart/cosmopolitan#1558 check** (`scripts/check_cosmo_tls_flags.sh`) has two halves.
  - The gate on a linked hull (`image IMAGE REFERENCE`) checks IDENTITY. Every `__get_tls_*`
    helper, and Hull's slow path, must match, instruction for instruction, a reference image
    linked from `cosmo_tls_flags.c` (`tests/cosmo/tls_flags_reference.c`). Before, it only checked
    that each helper's first instruction was `pushfq`.
  - The upstream report finds the toolchain's helpers by symbol in `libcosmo.a` and analyses them
    as shipped, independently of Hull's. It runs whether or not the gate passed.
  - The analysis follows each helper's control flow and fails closed. It reports "unrecognised"
    (never a pass, and "cannot establish", never "fixed", upstream) for any of these:
    - an instruction it does not know, an indirect jump or call, or a relocated jump or call
      (in an object file its target is not in the disassembly);
    - a jump outside the function, or falling off the end;
    - inside a `pushf` bracket, a push, pop or call, or a write to memory or `%rsp` (anything that
      could change what `popf` loads);
    - a helper the symbol table defines but the disassembly does not show.
  - Identity is judged by exact addresses, never by objdump's nearest-label text.
    - A call must reach the start of a compared function, or the slow path's weak
      `__tls_foreign_slow`. A rip-relative operand must be exactly `__tls_foreign`, `__hostos` or
      `__tls_index`. Anything else renders as unresolved and never matches.
    - `tests/cosmo/check_tls_identity.sh` links three mutants of `cosmo_tls_flags.c` and requires
      the gate to refuse each one: a call aimed one byte in, another data operand, and an extra
      instruction.
    - An independent review found that a call aimed one byte in passed as "exactly Hull's".
  - Outside a bracket too, the analyser refuses a push or pop, a write to memory or `%rsp`, and a
    relocation on anything but a rip-relative read. `push; ret` and a return-address overwrite were
    judged "preserves".
  - `xchg`, `xadd` and `cmpxchg`, which also write their source operand, are outside the accepted
    set: `xaddq %rsp,%rax` moved the stack unseen.
  - Mnemonics are matched whole, with an optional size suffix. A prefix match let the
    `addr32 call` / `addr32 jmp` that objdump prints for a 0x67 prefix pass as `add`, so a call or
    jump inside a pushf bracket was never followed and a clobbering helper was judged "preserves".
    An unstripped prefix word is now unrecognised, as is `cmpxchg` (it matched `cmp`).
  - Only the 64-bit `pushf` / `popf` open and close a bracket, since the depth counts 8-byte saves:
    `pushfw; pushfq; ...; popfw; popfq` balanced the stack and wiped CF / ZF / SF. A `data16`
    prefix is no longer dropped: AMD applies it to a near jump and truncates RIP.
  - Only a plain `ret` is accepted (`ret $n` popped the caller's stack; `retw` jumped to a 16-bit
    address), and a write to a segment register is refused (`%fs` / `%gs` move the TLS base).
  - Absolute and segment-relative memory destinations count as memory writes, and every
    `__get_tls_*` name is analysed, not only `__get_tls_r<reg>`.
  - A call is never followed, so a call with no pushf open is unrecognised, not a clobber: a
    fixed helper calling a flag-preserving local routine read as #1558 still open.
  - `upstream` reports CHANGED (exit 3, a CI notice) when no shipped helper is shown to clobber
    EFLAGS but some are unrecognised. A fix shaped like Hull's own (a register-saving slow path)
    can never be shown to preserve, so "every helper preserves" alone made the removal signal
    unreachable; measured: Hull's helpers as an upstream archive read CHANGED. Today's libcosmo
    still reads 15 of 16 clobbering.
- **The image gate checks that Hull's helpers save EFLAGS, not only that they are Hull's.** Its
  reference is built from the same `cosmo_tls_flags.c`, so identity alone passed a change that
  deleted every `pushfq` / `popfq`. Every linked `__get_tls_<reg>` must also begin with `pushfq`,
  hold one, and return only directly after a `popfq`; `tests/cosmo/check_tls_identity.sh` adds
  that mutant (both sides built from it), refused only by the new check.
  - 29 fixtures in `tests/cosmo/tls_flags_fixtures` test the analyser (no fixture depends on
    the assembler: a jump outside the function targets a file-local label), each `unknown_*` one for
    its specific reason, including the shapes an independent review found it had accepted.
  - `tests/cosmo/tls_flags_repro` is built twice in the cosmocc Windows E2E and run on Windows.
    With Hull's helpers it must print `ok`; that is the override's regression test. With the
    toolchain alone, its result is reported only when that build is shown to link upstream's
    own helpers.
  - Linux x86-64 runs the toolchain-only repro correctly (measured), so the behavioural check
    runs on Windows.
- Each of the four cosmocc 5.x workarounds (jart/cosmopolitan#1557, #1558, #1559, #1560) now
  records its upstream issue, its scope and a removal criterion that needs positive evidence of
  upstream correctness, beside the code. A table in CLAUDE.md lists all four.
- `check-keel-flags` changes:
  - It reports a make that fails with make's own error, instead of reporting no compile lines.
  - It checks Keel's TLS and codec adapters (`integrations/`) alongside the core and llhttp.
  - It checks that Keel's core and adapters and Hull's Keel-including TUs carry one
    `-DKL_ALLOC_ALIGNMENT`.
  - It runs every configuration a second time with `MAKEFLAGS=n` exported, which reproduces
    GNU make 4.4 on any make.
  - It takes `KEEL_FLAGS_VARS` for a caller's toolchain.
- The `check-keel-flags` self-test gains four negative probes:
  - the alignment query inheriting `MAKEFLAGS`;
  - a configuration make cannot parse;
  - llhttp at `-O2`;
  - the adapters alone at `-O2`.
- New `check-cc-probe` (in `make lint`) uses two fake compilers to check that Hull's flag probes
  accept no flag from a compiler that exits 0 and writes nothing, and every flag from one that
  writes the object.
- **The TLA+ models are checked in CI (Q4).** `make check-tla` (the models clean, every
  reachability predicate reached, every mutant caught; TLC pinned and SHA-256 verified) ran only by
  hand. `.github/workflows/tla.yml` runs it on every change to `docs/design/tla/`, its script or the
  workflow (92 checks, about two minutes). A model-sync gate like Keel's (the code a spec models,
  checksummed against a reviewed base) is a follow-up for the gateway work that owns that code.
- **The `stdin_secret` tests set their own signal state.** `read_secret` leaves alone a signal its
  caller ignores, by design, and the tests' reader inherited whatever the test binary was started
  with: under `nohup` (SIGHUP ignored) two cases failed, with SIGINT / SIGTERM / SIGHUP ignored by
  the launcher four did, and a blocked mask failed them too. The reader now sets every signal the
  cases send to its default action and unblocks it before it reads, so the suite passes however
  it is launched.
- **`make bench-wasm` builds again and measures the workload.** It included the long-split
  `hull/limits.h`. Beyond that it measured the wrong thing: a 32 MB guest heap (pool limit 4 MB) made
  every call instantiate (a ~0.75 ms floor on every row), the timed calls' return codes were
  ignored (a failed call was timed as work), its AOT came from plain `wamrc` without the bounds
  checks the runtime requires, and the AOT was never preloaded, which MDWE now makes the only way
  AOT code gets mapped. It now sizes the heap and limits per call (pooled up to 4 MB, as an app
  runs; it prints which), counts every failed call or output mismatch and exits 1, compiles AOT into
  `build/bench_aot/` with Hull's `wamrc` and `hull build`'s flags, preloads it, checks each module
  runs as AOT (`BENCH_REQUIRE_AOT=1` fails a run with none), embeds the `kv_store` fixture so the
  stateful workload runs, and passes gas within the runtime's int range.
- **The CFI build flavor runs the whole unit suite.** CI's `LTO + CFI (clang)` flavor only built;
  now it runs `make test` too, `test_cfi`'s wrong-typed-call death test included: an indirect call
  through a mismatched function type anywhere in Hull or its vendored code traps. 41 test link rules
  omitted `$(LDFLAGS)`, which carries CFI's `-fuse-ld=lld`, so under CFI + LTO they linked with GNU
  ld and failed; they now link like the product does.
- **`make e2e-vm-thread-all` passes under `make -jN`.** It ran its 11 suites through a sub-make that
  inherited the caller's `-j`, so the suites ran in parallel. Several listen on fixed ports that overlap
  (`e2e_examples` counts up from 19870; `e2e_http_timeout` uses 19894), and one suite's requests reached
  another's server: `make -j12 e2e-vm-thread-all` failed with "Not Found" and "server did not
  start". The sub-make now runs with `-j1`.
- **Compute and span e2e suites stop their servers on every exit path.** Ten scripts started the
  server under test as `( cd DIR && server ... ) &` and later killed `$!`. On macOS, `/bin/sh` (bash
  3.2) does not replace that subshell with the server, so the kill reached only the subshell and the
  server kept running, re-parented to init. A leaked server holds make's jobserver pipe:
  `make e2e-stream-meta` passed 10/0 and then hung for hours. The subshell now `exec`s the
  server, so `$!` is the server itself. The eight scripts without a cleanup trap now stop the
  server on exit, failure and SIGINT / SIGTERM as well (`e2e_stream_meta`, `e2e_spans_*`,
  `e2e_compute_{memops,memory64,aot_bounds,aot_shared_heap}`; `e2e_compiler_free` and `e2e_linker`
  already had one).

- **AddressSanitizer reaches the vendored code, nightly.** `make DEBUG=1 ASAN_VENDOR=1` instruments
  QuickJS, Lua, SQLite, mbedTLS, WAMR and the smaller vendored libraries too (DEBUG instrumented
  Hull's own code only). The nightly `nightly-asan-vendor` job builds that, checks the vendored
  objects are instrumented, and runs the unit suite and 17 server e2e suites under it;
  `nightly-asan-arm64` runs the unit suite under ASan on arm64. A sanitizer build of `hull` sets
  `detect_leaks=0:detect_stack_use_after_return=0` as its own defaults (`src/hull/entry.c`):
  LeakSanitizer cannot run in a sandboxed, non-dumpable process, and ASan's fake stacks made every
  WASM call fail WAMR's native-stack check.
- **Hull's real Seatbelt profile is tested on macOS** (`make e2e-seatbelt`). A live server is
  probed with `sandbox_check()`: granted reads and writes allowed (creating a file is checked by
  doing it); `.hull`, files outside the app, the home directory, writes under a read-only grant,
  fork, exec, bind after startup and outbound with no host refused; outbound allowed once a host is
  declared. A `--no-sandbox` control must answer "allow" to the same probes. Before, the Seatbelt
  tests applied a hand-written profile.

- **Release gates for the kernel sandbox.** `make e2e-sandbox-gates` (CI job `sandbox-gates`,
  Linux): with the `landlock_*` syscalls failing as on a kernel without Landlock
  (`tests/no_landlock.c`), `--require-kernel-sandbox` refuses to start before main runs, the
  default refuses and `--allow-degraded-sandbox` runs DEGRADED; in a test build
  (`make HL_SANDBOX_TEST_HOOKS=1`, never a release) a running app reads MDWE as on and its attempt
  to make written memory executable ends the process with pledge's `mprotect` refusal, while a
  `--no-sandbox` control succeeds. On Windows (no kernel sandbox) the first-run check now requires
  `--require-kernel-sandbox` and `HULL_REQUIRE_SANDBOX=1` to refuse. `e2e_compute_aot_bounds`
  requires `mdwe: on` alongside the AOT module running.

- **Direct edits of Keel's response header lines are confined and documented (INV-19).** Keel has
  no public way to remove a response header or reset the header block. So `res.json` / `html` /
  `text`, the default Content-Type and the error answer edit `hdr_buf` / `hdr_len` directly. That
  is now marked as a temporary workaround in `include/hull/shared/res_headers.h`, which also states
  the call order it relies on: a derived line is removed only by an operation that then sets a body
  (which clears Keel's stale `hdr_derived` bits), with no app code in between. The one bounded break
  is a failed body set that app code catches. A new invariant rule (`make check-invariants`) keeps
  any write of those lines, and any read of `hdr_derived`, inside that file. Keel plans a public
  header removal / replacement API for 4.0.1, which will replace the workaround.

### Added
- **The security receipt and the `hardened` profile (M3).** After phase 2 every runner logs one
  `[security]` line naming each protection as on, off or unknown, read back from the kernel rather
  than inferred: Landlock (ABI, threads restricted, TCP bind / connect, scopes), seccomp on every
  thread that existed at phase 2, `no_new_privs`, the dumpable flag, the core limit, MDWE, the sealed
  policy, PIE / RELRO / BIND_NOW / NX stack, the CET or BTI property note and their activation,
  vendored hardening, the signature; Seatbelt and the Hardened Runtime on macOS.
  `--security-receipt-fd N` writes the same as one JSON object (with the executable's SHA-256) to an
  inherited descriptor; `hull doctor --security [--json]` reports the binary and host.
  `--security-profile hardened` / `HULL_SECURITY_PROFILE=hardened` refuses to start, before any
  request or `app.main`, unless every mechanism profile version 1 requires is in effect, naming each
  missing one; it implies `--require-kernel-sandbox`, contradicts `--no-sandbox`,
  `--allow-degraded-sandbox` and `--allow-core-dumps`, needs `--verify-sig` with the platform layer
  verified, and is refused on a cosmo APE. On aarch64 it requires the BTI ELF marking (not BTI
  activation), so the current Ubuntu-built `hull-linux-aarch64` cannot use it: it refuses naming
  `binary.bti_marking`. Design: `docs/design/security_receipt.md`; tests:
  `test_posture` (including seccomp counted only when every thread has it),
  `tests/e2e_security_profile.sh` (`make e2e-security-profile`, both runners).

- **Absolute, read-only `fs.read` grants.** An `fs.read` entry may now be an absolute path
  (`"/etc/myservice/infer/"`, `"/var/lib/myservice/credentials.json"`,
  `"/etc/myservice/policy/*.json"`), for configuration another program owns; the app reads it
  by the same path. Each is its own root, resolved at start and held as a directory
  descriptor, so a link inside a granted directory cannot lead out of it. Refused: in
  `fs.write` (`absolute_write`), `"/"`, the home directory or above, anything in `~/.hull`
  (`too_broad`), anything overlapping the app or state directory (`overlaps_app_root`), a
  missing directory (`not_found`), Windows (`unsupported_on_host`). The kernel sandbox grants
  the real path read-only. `tests/e2e_fs_absolute.sh` (`make e2e-fs-absolute`).

- **`fs.stat` reports `uid` / `gid`; `app.process()` and `app.binary()` report the process's
  own identity.** `fs.stat(path)` now returns the numeric owner and group (`st_uid` /
  `st_gid`, from the same `fstatat`, no name lookup). `app.process()` returns `{ uid, euid,
  gid, egid, groups }` (`getgroups` for the supplementary list), so an app can refuse to start
  unless a credential file is, say, `root:<its group>` 0640. `app.binary()` returns `{ sha256,
  version }`: the SHA-256 of the executable a BUILT binary runs from (nil / null for an app run
  from source) and the Hull version, so a long-running process can tell that a newer build was
  installed under it. Both runners open the executable once before the sandbox (one `open`,
  nothing read) and hash it on the first call, cached after; reading the open descriptor needs no
  sandbox grant, and a binary replaced by `rename(2)` still reports the running file. Same field
  names in both runtimes; TypeScript declarations updated. On Windows (cosmo) the ids are what
  the Cosmopolitan libc reports. Not `package.sig`'s `binary_hash`, which is the build-time
  record (docs/app_api_reference.md).

- **`log.record(obj)`: one bare JSON object per line on stderr (`hull/log`, both runtimes).**
  For logs a program reads (`journalctl -u app -o cat | jq`): the object is written as one
  line with no time, level or `[app]` prefix. Hull encodes it in C without running app code
  (Lua raw accessors, keys sorted; JS own data properties of plain objects and arrays, no
  getter / `toJSON` / Proxy trap), escapes every C0 / DEL / C1 control and writes bytes that
  are not UTF-8 as `�`, so the line is always valid JSON and terminal-safe. At most
  65536 bytes of JSON, 65536 values and 32 levels; a cycle, a non-object record or a value
  JSON cannot hold raises and writes nothing. Written under the log lock, charged like a log
  record, and filtered as an INFO record (`-l warn` hides it). See
  docs/app_api_reference.md "Structured log records".

- **`hull/net/unix-socket`: one request / response exchange over a declared Unix-domain
  socket.** A local service that answers over a plain (non-HTTP) socket can now be reached:
  `exchange(path, { request, max_bytes, timeout_ms })` (Lua `require("hull.net.unix-socket")`;
  JS `import { unixSocket } from "hull:net:unix-socket"`, options `maxBytes`, `timeoutMs`)
  connects, writes an optional request (then shuts the write side), reads until the peer
  closes and returns the bytes (Lua a string, or `nil, message, code`; JS a promise of
  `{ text, bytes }`, rejecting with a coded Error). The manifest declares the sockets under
  `net = { unix_socket = { paths = { ... } } }` (JS `net: { unixSocket: { paths } }`), at most
  16, in the `http.unix_sockets` forms (absolute, `@state/`, app-relative) plus a whole `*`
  component standing for one path component (`/run/hs-tp-watch/*/whole.sock`). Every call is
  matched component-wise and re-checked on disk (no symbolic link below the root or the first
  `*`, the leaf a socket); a refused path is coded `denied`, 16 exchanges in flight per VM
  `busy`. The answer is capped (64 KiB by default, 1 MiB at most), the request at 64 KiB, and
  the whole exchange has one deadline (5 s by default, 60 s at most, never past the run's).
  Seatbelt grants exactly the declared sockets (a `*` entry as a regex); Linux adds the `unix`
  promise. Not supported on Windows: an app that declares sockets refuses to start there.
  `hull/net/*` is the namespace for raw transport primitives; protocol clients stay
  top-level. The entry rules and the on-disk check are now one shared module
  (`shared/unix_path.c`) used by `http.unix_sockets` too. Both runtimes; `hull inspect` lists
  the sockets. Tests: `test_unix_sock`, the Seatbelt regex and a kernel-level connect check in
  `test_sandbox_grant`, `fuzz_unix_match`, and `tests/e2e_unix_exchange.sh`
  (`make e2e-unix-exchange`).

### Changed
- **One zeroizer (H9).** Twelve private copies of the volatile byte-clear loop (`secure_zero` in
  `release.c`, `sign_release.c` and both runtimes' `mod_buffer.h`, `hull_secure_zero`, `key_zero`,
  `smtp_secure_zero`, `smtp_op_secure_zero`, `my_secure_zero`, `pg_secure_zero`, the two
  `scrub_free`s and an inline loop in `hl_my_dsn_scrub`) are folded into `hl_secure_zero` /
  `hl_secure_free_str` (`include/hull/utils/secure_zero.h`), now NULL-safe. No behaviour change.

- **Built on Keel's 4.0 development line.** Hull's vendored Keel moves from 3.6.0 to Keel main.
  Two behaviours change with it, both Keel's:
  - A request answered before its whole body was read (a multipart handler answering 4xx
    mid-upload, say) now closes its connection after the answer, through Keel's bounded drain,
    instead of keeping it alive.
  - When an SSE handler fails after its stream began, the error response no longer replaces the
    stream's committed body (which corrupted what the client had already received); the
    connection ends after what was sent.
  - A kept `res` or SSE stream written from outside its request (a timer, another request's
    handler) is reached through the request's pending suspension, as Keel's authority contract
    requires. While the request waits on an operation this works as before; while it waits for its
    body the write is now refused with an error, since Keel gives no way to reach it then. In Lua such
    a write is now compressed for its own client's `Accept-Encoding`, as in JS.
  Under `--vm-thread` the VM thread now carries Keel's execution context across each hand-off
  (`kl_http_server_exec_transfer_in` / `_out`), and a debug build (`make DEBUG=1`) builds Keel
  with its execution-context checks on.

### Fixed
- **An installed `wamrc` runs under `hull build` again.** `hull tools install` keeps a tool in the
  content-addressed store `~/.hull/blobs/tools/` and links `~/.hull/tools/<name>` to it. The tool
  sandbox granted the store read-only, and Landlock checks execute on the resolved file, so every
  `execve` of an installed tool failed (`EACCES`): on a Landlock host `hull build` never
  AOT-compiled with an installed `wamrc`, only warned "AOT failed" per module and shipped
  interpreter-only. The store is now granted read + execute (it holds only signed tool
  downloads; still not writable). CI did not see it: it uses a source-built `build/wamrc` in hull's
  own directory.

- **A refused Keel request call is handled, not ignored.** `kl_http_request_await_body` and
  `kl_http_request_send_response` return -1 when Keel refuses them (its contract: nothing changed),
  and Hull ignored the result at all eight call sites. The three multipart `await_body` sites now
  undo the park and fail the read with `req.multipart(): the server refused to read more of the
  request body` (a 500, or the app's own catch); the five `send_response` sites log one ERROR naming
  the call site. No app path reaching a refusal is known (Hull's own guards refuse first), so this is
  defensive. Measured with a pre-fix mutant (the result read and ignored): a refused read answered
  JS with no response at all and Lua with a 200 carrying a truncated result. The calls go through
  `include/hull/keel_calls.h`; `make HL_KEEL_REFUSE_TEST_HOOKS=1` adds `HULL_TEST_KEEL_REFUSE` for
  `tests/e2e_keel_refusals.sh` (`make e2e-keel-refusals`, both runtimes; never in a release).
- **The sandbox release gates ran in CI again.** The `sandbox-gates` job built with
  `HL_SANDBOX_TEST_HOOKS=1`, then ran `make e2e-sandbox-gates` without the flag; make saw another
  config and relinked `build/hull` without the probe, so the MDWE and scope gates were skipped (main
  read "4 passed, 0 failed, 2 skipped" and the job passed). The test steps now pass the build's
  flags, and with `HULL_REQUIRE_TEST_HOOKS=1` a missing hook fails the script instead of skipping
  (13 checks run).

- **A SIMD compute module is AOT-compiled on x86-64** (#1311). `wamrc` targets the generic CPU of
  an arch, SSE2 on x86-64, and refuses a SIMD128 module there, so `hull build` shipped it
  interpreter-only with a warning (15-45x slower). A failed x86-64 compile is now retried once
  with `--cpu=x86-64-v2` (SSE4.2: every x86-64 server CPU since 2009; SIMD code needs SSE4.1
  anyway). A module that compiles for the generic CPU keeps it, so the CPU floor rises only for a
  module that needs more. Each flag set is its own AOT cache key. aarch64 is unaffected (NEON is
  baseline). `e2e-aot-cache` covers it and now runs in the CI job that has a `wamrc` (it skipped
  everywhere before).

- **Deep recursion in `worker.dispatch` throws instead of crashing (JS, macOS).** A worker's JS
  stack limit was the app's (1 MiB by default), but Keel's pool threads have the platform default
  stack (about 544 KiB on macOS), so a deep recursion ran into the thread's guard page and the
  process died with SIGBUS. The limit is now never more than the thread's stack minus 128 KiB of
  headroom, and the `app.main` runner's own pool (the poll backend) gives its threads 8 MiB stacks.
  On macOS a server's workers therefore allow less recursion than its main thread until Keel's pool
  can size its threads.

- **AOT compute modules run under the Linux sandbox.** A built binary with an AOT-compiled
  `compute/` module was killed at its first `compute.call` (`pledge prot_exec for mmap`): WAMR's AOT
  loader maps code RW then RX, and the sandbox refuses executable memory from its first phase on.
  A built binary now maps its embedded AOT modules before the sandbox applies (no guest code runs
  then); the first call adopts the mapped module, and AOT is mapped nowhere else: a module the
  preload did not map runs its `.wasm`, or is refused, and a module refused once is refused the
  same way every time. A server whose manifest does not admit compute unloads them. The AOT e2e
  suites (`e2e_compute_aot_bounds`, `_memory64`, `_aot_shared_heap`, `_memops`, `e2e_spans_example`,
  `_multi`, `_hugefile`, `e2e_stream_meta`, `e2e_aot_cache`) now run with the sandbox on.

- **`hull deploy systemd` units start Hull.** The generated unit's `SystemCallFilter=@system-service`
  left out `seccomp` and `landlock_*` (systemd's `@sandbox` set), so Hull died with SIGSYS when it
  applied its own sandbox at start. The filter is now `@system-service @sandbox`, and the unit also
  drops every capability (`CapabilityBoundingSet=`, `AmbientCapabilities=`) and sets `LimitCORE=0`,
  `UMask=0077`, `ProtectClock`, `ProtectHostname`, `ProtectKernelLogs`, `ProtectProc=invisible` and
  `ProcSubset=pid`. `hull deploy systemd .` names the service after the directory instead of `.`
  (`deploy/..service`, `/opt/hull/.`). `tests/e2e_deploy.sh` checks both.

- **No sandbox WARN about an internal database that was never made (Linux).** An app whose
  modules reach no internal table gets no `.hull/internal.db` (by design), but the kernel
  sandbox still tried to unveil it and, on Linux, where Landlock cannot grant a file that does
  not exist, logged `unveil failed for the internal database` on every run from a fresh state
  directory (`hsctl --version` printed it). The warning is now given only for a file that
  exists. `sandbox_internal_db.absent_file_no_warn` in `tests/e2e_state_dir.sh`.

- **No migration notes about a database that is thrown away.** With no `-d`, Hull opens and
  migrates an implicit default (`<app_dir>/data.db`, or in memory from `/` or the home) before
  it can read the manifest; when the manifest's `databases.named.default` replaces it, that
  database is removed. Its `[hull:migrate] applied: ...` lines were still logged, so a built
  `app.main` tool keeping its database under `@state/` printed one per migration on every run,
  `--version` included (a CLI's log is quieted to warnings only after the app loads, and the
  implicit default is migrated before). Those notes are now held until the manifest has been
  read: dropped when the implicit default is replaced, logged as before when it is kept (a web
  app, or a tool with no manifest default). The persistent database was never migrated twice;
  only the notes were misleading. New `hl_migrate_run_ex` / `hl_migrate_log_flush` /
  `hl_migrate_log_drop`.

## [0.30.1] - 2026-11-29

A fix release for v0.30.0's command-broker frame queue, found by an independent audit: a stream
opened and closed at once could fill the queue and drop the broker for the life of the
process. New `exec` calls are now refused as `busy` once 4 MiB is queued for the broker.

### Fixed

- **`hull/exec`: the frame queue to the broker is bounded by admission (audit of 0.30.0).** A
  stream opened and closed at once frees its call slot while its RUN, up to 1 MiB of stdin, is
  still queued, so the in-flight cap did not bound the queue: about 35 such streams in one
  synchronous loop passed its 32 MiB limit and the broker was dropped, every later `exec` call
  failing until restart. Past 4 MiB queued and unsent, `exec.run` and `exec.stream` are now
  refused with code `busy`. Also: a channel that breaks stops asking for write readiness (the
  poll backend spun at full CPU), the heartbeat drops it if the drop timer could not be made, and
  a call whose RUN was already queued is no longer reported as failed while the broker runs it.

## [0.30.0] - 2026-11-28

`hull/exec` completes its liveness story: a stream command may declare `idle_ms`, ending it
once it has gone silent, and a heartbeat finds a command broker that is alive but wedged and
drops it, failing its calls instead of leaving them waiting for ever. A broker slow to exit no
longer kills the server at shutdown, and two pre-release audits hardened the broker channel:
frames to the broker are queued whole instead of written with a deadline that could leave one
half-written, and a long event-loop stall no longer drops a healthy broker.

### Added

- **`hull/exec`: an idle limit for stream commands.** A command declared `stream = true` may set
  `idle_ms` (JS `idleMs`, 100..2^32-2). The broker kills a stream once its command has written
  nothing for that long, and `result()` reports `timed_out` and the new `idle_timed_out` /
  `idleTimedOut`. Time the app spends not reading (a full window) does not count. It bounds a
  stream with no time limit whose reader has no request behind it (a timer, a task,
  `app.main`). `idle_ms` on a command without `stream = true` is refused at load. The startup
  report, `hull inspect`, the `--audit` end record, the `hull check` lint and `test.exec_stub`
  (`idle_timed_out` / `idleTimedOut`) all carry it.
- **`hull/exec`: a broker heartbeat.** While a call is in flight and the command broker has sent
  nothing for 15 s, the server pings it; with no answer 45 s later the broker is taken as wedged
  and dropped: every call fails as lost (`exec: the command broker stopped answering`) and
  `exec.*` is refused from then on, where a parked stream read, or a detached `exec.run`, used to
  wait for ever. The broker is not killed (the sandbox gives the server no `kill(2)` of another
  process): if it moves again it reads EOF and kills its commands; otherwise they die with the
  server. On macOS the router holds each command broker to the same, so one wedged command
  fails its own calls and the others keep working.

### Fixed

- **`hull/exec`: a broker slow to exit no longer kills the server at shutdown.** If the command
  broker had not exited 500 ms after its channel closed, teardown sent it `SIGKILL`. Under the
  Linux sandbox a `kill(2)` of another process is refused by killing the caller, so the server
  died with `SIGKILL` instead of exiting with its own status. The broker is now left: it exits on
  the channel's EOF once it runs again, and otherwise dies with the server (`PR_SET_PDEATHSIG` on
  Linux, its exit watch on macOS), with its commands.
- **`hull/exec`: broker-loss and heartbeat hardening (pre-release audit).**
  - **Broker lost:** the server now closes the broker's channel before it fails the waiting calls. A call
    a failed run makes at once (a retry from a timer or `app.main`) is refused, never left waiting
    for an answer that cannot come when the broker's end was still open (a malformed frame).
  - **Frames to the broker are queued, never part-written:** the server wrote each RUN, KILL,
    stdin, read-window and heartbeat frame with a blocking deadline (1 s, 200 ms for a ping and a
    kill). A broker briefly not reading (busy starting a call, the channel full of stdin) failed
    the call, and the frame left half-written on the channel made the broker read every later
    frame out of step. Frames are now queued whole and sent in order as the channel takes them,
    so a slow broker only delays them. A broker that reads nothing for the 45 s heartbeat wait is
    dropped (`exec: the command broker stopped reading`).
  - **Event-loop stall:** a healthy broker is no longer dropped after app code held the event loop
    past the 45 s wait (a long synchronous `compute.call`, a task, a handler with a raised
    `request_ms`) while a call was in flight. The loop ran its timers before reading the broker's
    answer, which had arrived during the stall; the heartbeat now reads what the broker sent
    before it decides.
  - **`idle_ms = 0`** (none) is accepted on a command without `stream`, as documented.
  - **Docs:** say that a command blocked reading stdin the app has not sent is silent for `idle_ms`.

## [0.29.0] - 2026-11-28

`hull/exec` gains `exec.stream`: a command declared `stream = true` is read as it writes and
fed stdin while it runs, held to a 256 KiB window per pipe, with `hull test` stubs, lint and
`hull inspect` support. `--audit` now records every `exec.run` and `exec.stream` call, a
stream's queued output counts against the heap limit, and on macOS one slow command broker no
longer stalls the others.

### Added

- **`--audit` records for `exec.run` and `exec.stream`.** Each call writes a `start` record
  (command name, escaped arguments, stdin length) and an `end` record (outcome `done` / `busy`
  / `refused` / `lost` / `cancelled`; for `done` the status, signal, `timed_out`, duration and
  output byte counts; a stream's stdin bytes written). Output and stdin are never logged.
- **`exec.stream` output queued for the app counts against the heap limit**, as other
  off-heap copies do. A chunk counts until the app reads it, and a write's copy until it is sent.
  Past the limit a write is refused `busy`, and a chunk that arrives ends its stream with the
  reason in `result()`. The windows already bound this to 4 MiB for 8 streams.
- **`hull/exec`: the broker side of streamed, long-running commands** (docs/design/exec_stream.md,
  PR 1 of 3). A declared command can be marked `stream = true` in the encoded policy, with its own
  timeout (any length, or none) and output and stdin totals (any size). The command broker and the
  macOS router stream such a call's output in chunks as it is written and take its stdin as the app
  writes it. Each pipe is held to a 256 KiB credit window, so an app that stops reading stops the
  command and Hull never holds more. Credit or stdin past those bounds, or a stream request for a
  command that is not a stream command, ends the call. `exec.run` on a stream command still works,
  under the usual 60 s and 16 MiB limits.
- **`exec.stream`** (Lua `exec.stream(name, args, { stdin, stdin_open })`, JS
  `exec.stream(name, args, { stdin, stdinOpen })`), for commands declared with `stream = true`.
  It returns a stream object at once: `read()` (a chunk `{ fd, data }`, or nil / null at the
  end), `write()`, `close_write()` / `closeWrite()`, `close()`, `result()`, and `for await` in
  JS. An app that stops reading stops the command. A stream that is closed, collected, or whose
  request goes away kills its command. A chunk goes out as soon as the app has caught up, so a
  request / reply over stdin and stdout waits for no coalescing delay. Not in this release: a
  liveness check for a wedged broker on a stream with no time limit.
- **`test.exec_stub` answers `exec.stream`** (JS `test.execStub`): a stub's `chunks` are read in
  order, then its result; `on_write` (JS `onWrite`) answers each write with more chunks; the
  chunks are cut at the command's totals as the broker cuts them. Nothing waits, so a stream stub
  works inside a `test.get` request. Needs a host with the command broker (Linux, macOS).
- **Stream commands in `hull build` / `hull check`, `hull inspect` and the startup report.** The
  lint WARNs about a stream command with no time limit, one over 60 s, or no total on an output;
  `hull inspect` shows a stream command's own limits and the `exec.run` limits derived from them;
  the startup report marks each stream command and its time limit.
- **`fuzz/fuzz_exec_frames`**: drives a real command broker with fuzzed RUN / KILL / CREDIT /
  STDIN frames (`make fuzz-exec-frames`, 60 s in the Linux exec-broker CI job).

### Fixed

- **`hull/exec` on macOS: one slow command broker no longer stalls the others** (#1234). With
  two or more declared commands, the router forwarded each call to its command's broker with a
  blocking write. A broker still starting earlier calls held the router for up to 5 s, stalling
  every other command's replies, and a write that timed out shut that command off until the app
  restarted. Each command broker now has its own outgoing queue that the router writes as the
  broker reads it, a call killed before its request went out is simply dropped, and only a broker
  that takes nothing for 60 s is treated as lost.

## [0.28.0] - 2026-11-27

`hull/exec` on macOS gives each declared command a sandbox of its own and runs every call under a
keeper, so a killed broker takes its calls; the v0.26.0 command-entry keys `fs` and
`unix_sockets` are now refused (breaking). The sandbox refuses a second listener,
`http.fetch` reaches declared Unix-domain sockets, `manifest.hosts` entries may name a port,
and Keel moves to 3.6.0.

### Security

- **The sandbox refuses a second listener** (#1226). Keel bound the server's listener only when
  the run started, after the kernel sandbox, so the sandbox allowed `bind(2)` on any address and
  port for the server's whole life: native code running inside Hull could open a listener of its
  own. Hull now binds and listens on `-b` / `-p` itself just before the sandbox applies and hands
  the socket to Keel, and the sandbox then refuses later binds: every bind on macOS (Seatbelt denies
  `network-bind`), and TCP binds on Linux 6.7+ (Landlock ABI 4, `LANDLOCK_ACCESS_NET_BIND_TCP` with
  no rule; vendor/pledge patch 0006). Landlock has no right for a UDP or Unix-socket bind, so on
  Linux those stay possible. An older Linux kernel still allows a TCP bind; the `[sandbox] applied`
  line reports `bind: refused` or `bind: kernel`. A port already taken is now reported before `app.main` runs (an app with
  both `app.main` and routes), not after it. A main-only CLI binds no port.

- **`hull/exec` on macOS: each declared command has a sandbox of its own** (#1218,
  docs/design/exec_broker_macos_isolation.md). macOS refuses a second sandbox in a sandboxed
  process, so the broker applied one Seatbelt profile that every command inherited: each
  command got the union of every command's `host` and `manifest.fs` grants, `AF_UNIX` when any
  command set `host.unix_sockets`, and could exec any declared binary itself, outside that
  command's argv shape. With two or more commands the broker is now a router: it starts one
  broker per command, each holding that command's policy alone and applying that command's
  profile, then locks itself with no exec, no fork and no file access. A command now reaches
  only its own grants, as on Linux. An app with one command is unchanged. Every call now runs
  under a keeper, the command's parent, which kills and reaps it when its broker goes: a broker,
  a command broker or a router killed with `SIGKILL` no longer leaves running commands (it did
  before, as macOS has no parent-death signal). Only a keeper itself killed with `SIGKILL`
  leaves its one call running until it exits (the startup `exec: limit:` line says so). Later
  calls to a lost command fail with "the command broker is gone". Each extra broker costs about
  4 MB and 1.6 ms of start, a keeper about 0.85 MB per running call. A macOS app whose command relied on another command's grants (never a
  documented guarantee) loses them; `hull inspect` prints each command's own authority on both
  platforms.

### Removed

- **`hull/exec`: the v0.26.0 command-entry keys `fs` and `unix_sockets` are refused.**
  v0.27.0 read them as `host = { read, write }` and `host.unix_sockets` with one WARN and
  announced their removal. A manifest that still uses them on a command entry (JS `fs`,
  `unixSockets`, `unix_sockets`) now fails to load, the error naming the command and the
  replacement (`exec.<name>.fs: removed in 0.28.0, use exec.<name>.host`). Move absolute
  grants and local sockets to `host = { read, write, unix_sockets }` (JS `host: { read,
  write, unixSockets }`), and app-relative grants to `manifest = { fs = { ... } }`. The
  `hull check` lint for the old keys and their `@deprecated` TypeScript members are gone;
  the policy encoding is unchanged.

### Added

- **`http.fetch` over a declared Unix-domain socket** (#1228). `http = { unix_sockets = {...} }`
  (JS `http.unixSockets`) lists the sockets an `http+unix://` URL may dial: an absolute path,
  `"@state/<rel>"` or an app-relative path. The URL names a socket by the entry's own spelling,
  percent-encoded (`http+unix://%40state%2Finfer.sock/v1/infer`), and Hull dials the resolved
  path, so a sidecar can live in the state directory. Each dial checks the path again (no
  symbolic link below the root, the file a socket); an undeclared socket is refused with code
  `denied`, and a redirect may not leave the socket; each redirect hop checks the path on disk
  again. A JS app may also spell it `unix_sockets`; a list that is not one of at most 16
  strings, or (JS) given in both spellings, refuses the app at load. `hull inspect` lists the
  sockets and marks an absolute one. On macOS the Seatbelt profile names the sockets; on Linux
  the capability layer is the boundary (Landlock cannot restrict a connect by path).

- **`manifest.hosts` entries may name a port** (#1227). `"127.0.0.1:8081"`, `"*.internal:9000"`,
  `"*:443"`, `"10.0.0.0/8:5432"` and, for IPv6, `"[::1]:8081"` admit only that port; an entry
  without one admits every port, as before. A bare `"127.0.0.1"` let an app reach every service
  on loopback (a local database, the agent API); naming the port lets it call one sidecar and
  nothing else. The port checked is the one the call dials (the URL's or its scheme's default;
  a DSN's or its backend's default), for `http.fetch` and the sync calls (every redirect hop
  too), `ws.connect`, `smtp.send`, `db.open`, `kv.open` and the `ssh` grants, which share the
  matcher. A malformed port (`0`, over 65535, a leading zero, letters) refuses the app at load,
  naming the entry, and `limits.trusted_proxies` takes none. So does an empty entry (`""`),
  which was accepted before and matched nothing: remove it. A CIDR entry whose network or prefix
  cannot match anything (`1.2.3.4/33`, a prefix with a sign or a space) is refused at load too;
  it passed the check and then matched nothing. A refused call names the port when an entry has
  one. Covered by `tests/e2e_host_port.sh` and `test_host_match`.

### Changed

- **Keel 3.6.0** (from 3.4.0; 3.5.0 and 3.6.0 notes in `vendor/keel/CHANGELOG.md`). A client
  that hangs up while its request is suspended on a Hull wait (`exec.run`, `http.fetch`,
  `db.async`, `hull.sleep`, `compute.async`, ...) now cancels the wait at once: the
  continuation is cancelled the way a teardown cancels it, and nothing is written. Before, the
  wait ran to its own end and its response went to a closed connection. Also from Keel: a
  graceful stop closes the listener and ends keep-alive at its start, so a load balancer fails
  over during the drain; a request head has an absolute deadline (`header_timeout_ms`, the
  read timeout by default; Hull's own 10 s `--header-timeout` is shorter and still applies);
  pipelined requests and over-sent bodies close the connection instead of hanging the client;
  multipart part headers are parsed in linear time and capped at 8 KiB; and a streamed
  response gets nothing appended after its terminating chunk.

### Fixed

- **`hull/exec`: a client that disconnects mid-call takes the command** (#1224). The request's
  op was suspended with the connection's fd off the event loop, so no hang-up reached it and a
  declared command ran on to its `timeout_ms` (60 s in the report). Keel 3.6.0 cancels the
  suspended request on the client's FIN or reset; the op's free sends `KILL`, so the command
  stops within a moment, on the single broker, the macOS router and Linux alike, and the
  command runs again for the next client. Covered by the `client disconnect` cases of
  `tests/e2e_exec_broker.sh` and `tests/e2e_exec_broker_macos.sh`.

## [0.27.0] - 2026-11-26

`hull/exec`: each declared command has its own `manifest` (a strict subset of the app manifest)
and a `host` table for absolute grants and local sockets; the v0.26.0 entry keys are deprecated.

### Changed

- **`hull/exec`: a command entry has its own `manifest`, a strict subset of the app manifest.**
  `exec.<name>.manifest = { fs = { read, write } }` uses the app's own `fs` syntax and meaning
  (paths under the app directory or `"@state/"`, the same parser), and every other app field
  there is refused naming the command and field (`exec.report.manifest.hosts: an app capability
  a command cannot be given`; a pin there: `it belongs on the command entry`). The broker grants
  each entry as exactly the file or directory it names: `.`, `@state`, a pattern and a path that
  does not exist at start are refused for a command, because its kernel grant is its whole
  boundary (an app's own is narrowed again in process). `path`, the `sha256` pin, `argv` and the
  new `host` stay on the entry; `host = { read, write, unix_sockets }` holds the absolute grants
  and local sockets no app field names. On macOS every command still gets the union of all
  commands' grants. A command's grant is its own: it need not lie inside the app's `fs`. Also
  refused at start: a relative grant in a tool run from `/` or the home, one reaching either
  root's `.hull`, and a write grant to the app's database or its sidecars. The broker walks
  each grant by descriptor and grants that descriptor, so a component swapped for a symbolic
  link cannot redirect it. `hull inspect` shows each command's grants and, per platform, what
  every command can actually reach (on macOS the union, including `exec` of every declared
  binary); `hull agent overview` lists them.

### Security

- **`hull/exec` child manifests: audit 53 fixes, before the first release with them.**
  - `hull inspect` showed none of a command's v0.26.0 `fs` grants when the entry also had a
    `host` table (`host = { unix_sockets = true }`), though they were enforced, including in
    the macOS union. It now takes the grants as the extractor does. Its exec section also puts
    every manifest string on one line (a newline in a planted `package.sig` forged output
    lines) and skips non-string entries instead of crashing.
  - A directory grant whose containment of the app or state directory could not be judged (a
    directory the broker could not search, no descriptor left, past 256 levels) was taken as
    "not contained" and granted, `.hull` included. It is refused, and so is a write grant
    whose database directory exists but cannot be walked.
  - A file database whose DSN the registry refused (a planted symbolic link at its `-wal`) was
    left out of the protected list, so a command could remove the link and a later
    `db.connect` opened a live database it could write. The start is refused.
  - A child grant holding a control character is refused; the error names the entry without
    quoting its bytes (it reached the broker's report and forged a log line).
  - The broker's read limit for the POLICY frame did not count the roots and database paths
    in front of the policy, so an exec section near the 1 MiB limit failed to start with a
    misleading error.
  - JS: a command field given under both spellings (`unixSockets` and `unix_sockets`,
    `timeoutMs` and `timeout_ms`, ...) is refused (one was read, the other signed and shown by
    `hull inspect`), and a `null` first spelling counts as absent, so a legacy `unix_sockets`
    beside `unixSockets: null` is read instead of dropped.

### Deprecated

- **`hull/exec`: `fs` and `unix_sockets` on a command entry** (the v0.26.0 spelling) are read as
  `host = { read, write }` and `host.unix_sockets`, unchanged in meaning, with one WARN at
  start; `hull check` names each use. Both spellings for one grant are refused. They are refused
  from 0.28.0.

## [0.26.0] - 2026-11-25

`hull/exec`: an app runs the commands its manifest declares, through a command broker on Linux
and macOS, with argument shapes, an optional `sha256` pin, stdin, and `hull test` stubs.

### Added

- **`hull/exec`: stdin for a declared command.** A command that declares `stdin_max` (JS
  `stdinMax`, 1 byte..1 MiB) takes `exec.run(name, args, { stdin = bytes })` (JS a string, sent
  as UTF-8, or an ArrayBuffer / typed array): the broker writes it to the child's stdin as the
  child reads it, and drops the rest when the child exits first. Without `stdin_max` the child
  reads `/dev/null` and a call passing stdin is refused; a longer stdin is refused by the
  binding and again by the broker. It is the channel for secrets and records (never argv, never
  logged). Under `hull test`, a stub function gets the stdin as its third argument. `hull
  inspect` shows the limit.

- **`hull/exec` on macOS** (docs/design/exec_broker.md, part 3). The command broker now runs
  on macOS under one Seatbelt profile: deny by default, `exec` only of the declared binaries,
  the fork right limited to the broker's own image (so a command gets `EPERM` from `fork`,
  `vfork` and `posix_spawn`), reads of the system trees and each command's `fs.read`, writes of
  `/dev/null` and `fs.write`, `AF_UNIX` only with `unix_sockets`, no other network. Two limits
  macOS imposes, logged at start as `exec: limit:` lines: every command gets the union of the
  app's grants (no nested sandbox), and a broker killed with `SIGKILL` leaves its running
  commands until they exit (no parent-death signal; a server killed with `SIGKILL` still takes
  them). A command may not be the hull binary itself there. The host-specific code now sits
  behind `hull/cap/exec_platform.h` (`cap/exec_broker_linux.c`, `cap/exec_broker_macos.c`),
  each with its own unit test; the Linux broker is unchanged. OpenBSD is not supported.

- **`hull/exec`: the `sha256` pin and the command lint** (docs/design/exec_broker.md, part 4).
  A declared command may set `sha256` (64 hex characters): the broker hashes the main
  executable from the descriptor it execs, at start (a mismatch refuses the app) and before
  every call (a mismatch fails the call naming the digest found), so a binary rewritten in
  place is caught as a replaced one already was. `hull build` and `hull check` warn about risky
  commands: a general-purpose program (shell, interpreter, `env`, `find`, `ssh`, `curl`,
  `sudo`, ...), a path outside `/usr` `/bin` `/sbin` `/opt`, a slot with no `chars` / `enum`,
  a slot with `allow_dash`, a slot after fixed arguments with no `--`. `hull inspect` shows the
  pin.

- **`hull/exec`: the command broker (Linux)** (docs/design/exec_broker.md, part 2). `exec.run`
  now runs the declared command on native Linux. A broker (this binary in a hidden mode) is
  spawned before the sandbox, given the policy once, and runs each call after matching it again
  and enforcing admission itself (8 in flight, each command's `concurrency`, 32 MiB of output
  held until delivered). Each child gets its own Landlock domain (execute only its binary and
  loader), a seccomp filter that refuses process creation, credential changes and non-`AF_UNIX`
  sockets (`AF_UNIX` only with `unix_sockets`), `PR_SET_PDEATHSIG`, a timeout kill, and capped
  output. A replaced binary fails with ESTALE ("restart the app"); a `#!` script, a set-user-ID
  binary or one with file capabilities is refused at start. Below Landlock ABI 6, or on a host
  with no broker, the app is refused at start unless `--allow-degraded-sandbox`; Windows always.
  `hull inspect` and `hull agent overview` list the declared commands, with the scope of
  `unix_sockets`. New invariant lints INV-16 (process creation only in the files that already
  spawn) and INV-17 (every declared-command start matched by `hl_exec_check_call`). Tests:
  `tests/e2e_exec_broker.sh` (`make HL_EXEC_TEST_HOOKS=1`, CI job `exec-broker`).

- **`hull/exec`: declared commands, part 1** (docs/design/exec_broker.md). A manifest `exec`
  section declares each command an app may run as a shape: an absolute path, fixed
  arguments, and slots (`prefix` / `suffix` / `chars` / `min` / `max` / `enum` / `repeat`;
  no regex) whose values never start with `-` unless the slot allows it. The section is
  encoded once in C by both manifest extractors, validated in full (`cap/exec.c`,
  `hl_exec_policy_validate`), sealed with the manifest, and checked by one matcher
  (`hl_exec_check_call`). An unknown key or a value out of range
  refuses the app. `exec.run(name, args)` (Lua `hull.exec`, JS `hull:exec`)
  matches the call, and under `hull test` answers from a stub (`test.exec_stub` /
  `test.execStub`). Fuzzed by `fuzz_exec_policy` and `fuzz_exec_slot`; `make e2e-exec`.

### Fixed

- **`hull/exec` (Lua): an over-long argument list raised "invalid option '%u'"** instead of
  saying the arguments are longer than 64 KiB together (Lua's formatter has no `%u`).

- **`make check-types` failed on macOS** since the macOS broker: its `hull/exec` probe app
  declared `/bin/true`, which macOS does not have; it uses `/usr/bin/true`.

- **`hull check` and `hull build --sign` / `--flavor` refused every app declaring `exec`.** The
  tool-side module resolve did not see the `exec` section, so `hull/exec` failed with "requires
  an `exec` section". It is now passed through, as `tui` and `gpu` are.

## [0.25.0] - 2026-11-24

TypeScript entries and build plugins run on a cosmo hull on Windows.

### Added

- **TypeScript entries and build plugins run on a cosmo hull on Windows** (#1188). `hull
  app.ts`, `hull test` of a TypeScript app and a `hull.build.json` app no longer fail there
  with "do not run on Windows yet". Cosmo's socketpair on Windows is a pair of duplex pipes,
  and `send()` refuses `MSG_NOSIGNAL` on it (EINVAL): the channel now writes there with
  SIGPIPE blocked and takes a pipe as the plugin's fd 3. A bundled plugin's directory is given
  in cosmo's own `/C/...` spelling. There is no kernel sandbox on Windows, so a plugin runs
  under the capability layer and the plugin preset only, as the app does. `test_child_channel`
  no longer runs `/bin/sh` (its children are the test binary), and the Windows e2e workflow
  runs it, `test_build_plugin`, a TypeScript app and the build-plugin fixtures.

## [0.24.1] - 2026-11-24

A types fix: a TypeScript app can declare `hull/sse-client` in its manifest without a cast.

### Fixed

- **`hull/sse-client` can be declared from TypeScript.** `types/hull` left it out of
  `Hull.ModuleName`, so a typed manifest naming `"hull/sse-client@1"` failed `hull check
  --types` (TS2322) and needed a cast. `make check-types` now also checks that
  `Hull.ModuleName` is exactly the module registry, so a new module cannot be left out
  again.

## [0.24.0] - 2026-11-24

Streamed HTTP responses and a Server-Sent Events client: `http.async.stream` hands a
response over as it arrives, with a bound on its life and backpressure for a slow reader,
and `hull/sse-client` parses an event stream over it, in both runtimes. A cosmo hull now
runs TypeScript entries and build plugins on Linux and macOS (not yet on Windows, #1188).
Upgrade note: a server whose port is taken now exits 1 instead of 0, so a supervisor or a
script that relied on status 0 there sees the failure.

### Added

- `http.async.stream(method, url, opts?)` (JS `httpClient.async.stream`): a response
  handed over as it arrives - status and headers as soon as they are in, then the body
  chunk by chunk (Lua `res.read()`, JS `read()` / `readText()` / `for await`). Timeouts
  up to the headers and between arrivals (`idle_timeout_ms`), a bound on the whole stream
  (`life_ms` / `lifeMs`, 10 min by default, up to 24 h, code `life` past it), a `max_bytes`
  cap, and backpressure for a slow reader: once `buffer_bytes` (1 MiB by default, 32 KiB
  to 16 MiB) is nearly full Hull stops reading the connection (Keel 3.4.0's client
  pause), so the server is held back by TCP flow control and the reader gets the whole
  body. No redirects. Both runtimes.
  An open stream holds one of the VM's 64 requests in flight; a stream whose read
  returned the end or an error gives back its slot and its buffer at once (later reads
  return the same, `close()` does nothing), and at the cap both runtimes collect garbage
  once before refusing `busy`. A JS stream is never collected while a read on it waits,
  and `readText()` returns whole characters only. The integer options take numbers only
  (audit 52).
- `hull/sse-client`: the HTML standard's Server-Sent Events parser over such a stream
  (`sse.events(res)` / `sseClient.events(res)`, and the parser alone). Both runtimes.
  Parsing is linear in the input, one event is capped at `max_event_bytes` /
  `maxEventBytes` (1 MiB by default, code `too_large`), and `events()` closes the stream
  at the end, on an error and when a loop over it is left early (Lua `break`, through a
  to-be-closed value). A Lua read error is a table with `code` and `message`. `retry`,
  a CR at the end of a chunk, an empty `event` field and a byte-order mark split across
  chunks follow the standard (audit 52).

### Fixed

- **A server whose port was taken exited 0:** `hull app.lua` (and a built server) on a port
  another process held logged `listening on ...`, then `bind failed`, and exited with status 0,
  so a supervisor or a script took a server that never started for a clean run. It now exits 1,
  and the `listening on` line is logged only once the server is listening, naming the bound
  port.

- **A cosmo hull could not run TypeScript or build plugins:** on the `hull-cosmo` binary
  (what `install.sh` gives the BSDs and any host without a native build), `hull app.ts`,
  `hull test` of a TypeScript app and every `hull.build.json` app failed with "build plugins
  need a native hull" (#1173). The plugin channel now runs on a cosmo APE on Linux and macOS
  (the BSDs take the same path but are not yet tested). On Linux, the APE loader a cosmo hull runs under is granted read + execute in the
  tool sandbox so the hull can start its own plugin processes, and the sandbox's thread check
  counts cosmo's own threads when `/proc` is out of reach (inside a plugin's inherited
  Landlock domain). Windows is not covered yet: there the pipeline fails with "build plugins
  and TypeScript entries do not run on Windows yet" (#1188). On a cosmo hull outside Linux and
  OpenBSD there is no kernel sandbox, so build plugins (code from the app's repository) run
  unsandboxed; Hull now says so in one WARN when it first starts one (audit 52).

- A dynamically linked Hull binary on a system with glibc 2.42 or later (Arch, and
  distributions following it) was killed by its own Linux sandbox at its first
  terminal-settings call: `ctx.stdin:read_secret` / `readSecret` reading from a
  terminal (hscli's `login`), and a TUI entering raw mode. glibc 2.42's
  `tcgetattr` / `tcsetattr` use the termios2 ioctls (`TCGETS2`, `TCSETS2`,
  `TCSETSW2`, `TCSETSF2`), which the `tty` promise did not allow; it does now
  (vendor/pledge patch 0005). Until an app is rebuilt, piping the secret on stdin
  avoids the terminal path.

## [0.23.4] - 2026-11-22

One fix: a built CLI (an app with `app.main` and no handlers) no longer prints Hull's own INFO
notes before its output. No upgrade notes; Hull's notes are still there at a debug level.

### Fixed

- **A built CLI printed Hull's own notes before its output:** every `app.main` program run
  started with a line such as `12:25:03 INFO  [hull:c] using CA bundle: /etc/ssl/cert.pem`,
  `--version` included (hscli), and a first run listed each migration applied (hsctl). An
  app with `app.main` and no handlers now prints its output, its own `log.*` records and Hull's
  warnings; Hull's notes need `--verbose` under hull (`hull --verbose app.lua`) or a debug log
  level (`--hull-l debug` in a built binary). A web app's log is unchanged. Migrations that run
  before the app loads (an implicit `data.db` or a `-d` database) still print their notes.

## [0.23.3] - 2026-11-22

One fix: on Linux, `hull check` failed TypeScript apps (any app with a build pipeline) and apps
with a state directory that a standalone `hull test` passed, because its test step ran inside
the tool sandbox the manifest step had applied. No upgrade notes.

### Fixed

- **`hull check` failed on Linux for apps a standalone `hull test` passed:** a TypeScript app
  (or any app with a build pipeline) with `stdlib:ts-erase@1: store_failed`, and an app with a
  state directory with `[app-context] fs policy: permission`. Its manifest and import steps
  apply the tool sandbox to the process they run in, and the test step then ran inside it: under
  Landlock the pipeline child could not read the result store's seal key
  (`~/.hull/tool-cache.key`) and the app context could not make the state directory. Those
  steps now run in a child, so the test step runs as `hull test` does. A `HOME` under `/tmp`,
  which the sandbox grants, hid it; the e2e now also runs with `HOME` outside it. Found running
  hsctl's `make check` on Linux.

## [0.23.2] - 2026-11-21

Audit round 51 and the round 50 leftovers, all Low, plus hsctl's platform gaps 10 and 11.
`hull check` now passes an unsigned app, reporting verify as skipped (`--require-signature`
keeps it strict), and `hull build` leaves the app's `tests/` directory and its root tooling
configs out of the binary. The fixes: a Lua manifest extraction that could abort the process
or leak on out of memory, JS buffers and images that left a stale error pending after
`close()`, `read_secret` dropping a signal in a narrow window, and small tooling items. Read
the upgrade notes: both gap changes alter what an existing command does.

### Upgrade notes

- **`hull check` no longer fails an unsigned app.** With no `package.sig` or `hull.sig` in the
  app directory its verify step is skipped and says so. A pipeline that relied on bare
  `hull check` failing an unsigned app passes `--require-signature` (or any verify option,
  such as `--developer-key`). A signed app is verified exactly as before.
- **`hull build` leaves out `tests/` and the app root's `package.json`, `package-lock.json`,
  `npm-shrinkwrap.json`, `tsconfig*.json`, `jsconfig.json` and `hull.build.json`.** An app
  that requires or imports one of them at run time now fails the build, naming the file; move
  that code out of `tests/` (e.g. into `lib/`). Files with those names deeper in the tree still
  ship.

### Changed

- `hull build` no longer embeds the app's `tests/` directory or the tooling configs at its root
  (`package.json`, `package-lock.json`, `npm-shrinkwrap.json`, `tsconfig*.json`, `jsconfig.json`,
  `hull.build.json`); it lists what it left out and refuses an app that requires / imports one
  (hsctl gap 11).
- `hull check` passes an unsigned app. With no `package.sig` or `hull.sig` in the app
  directory, its verify step is skipped and says so (`verify skipped: <app> is unsigned`).
  Before, an app built without `--sign` could never pass `hull check`, whatever its types,
  manifest and tests said. `hull check --require-signature` is the explicit way to require a signature: an
  unsigned app then fails (`verify failed: <app> is unsigned and --require-signature was
  given`). An option for verify (`--developer-key`, `--platform-key`, `--gethull-key`,
  `--binary`, `--no-verify-platform`) also still runs it. Any `package.sig` / `hull.sig`
  entry, a dangling link included, is verified as before.

### Fixed

- JS `WasmBuffer`, `WasmInstance` and `HlImage` (the twins of audit 50's MappedBuffer): a second
  `close()` or a getter after `close()` no longer leaves a TypeError pending that the next binding
  reported as its own error; new lint INV-15 (audit 51).
- Lua out-of-memory paths (audit 50 residual): the manifest extractor counts each copied string as it stores it, so a raise part-way through an array no longer leaks the copies (and a half-copied named database is freed); `db.udf.register` keeps its functions before allocating its context and gives the first back when the second cannot be kept; a UDF raising a number no longer converts it outside a protected call.
- Lua `app.main` parked on a wait no longer leaves its coroutine active: a
  middleware dispatched during the wait passed `ctx.stdin:read()`'s "app.main's
  own code" gate and could block the loop (audit 50).
- Lua manifest extraction runs under `lua_pcall` where no caller protects it
  (audit 51): out of memory part-way, `hull.db._internal_conn` no longer leaks
  the copied strings and startup fails cleanly instead of aborting. Error
  objects read outside a protected call (worker.dispatch, a failed top level or
  test case) format numbers without converting them in place.
- Tooling (audit 51): `hull plugins generation` refuses a terminal stdout (the bundle carries
  plugin output bytes raw); the JavaScript frontend's heap and instruction-limit verdicts say
  which limit was reached instead of "[unsupported type]"; `global` followed by `intrinsic` on
  the next line is no longer refused as a global declaration.
- `read_secret` / `readSecret` on a terminal no longer drops a caught signal (SIGHUP, SIGQUIT, ...)
  that arrived after its last check, or with a failed `tcgetattr` after a hangup: it is
  raised once echo is back on (audit 51).

### Tests

- `jobs.cleanup`'s "before rounds up" case takes its cutoff from the row's own
  `updated_at`, so it no longer fails when a second ticks mid-test (both runtimes).
- Audit 50 coverage: Lua `ctx.stdin:read_secret` scrubs its buffer when the line's string
  cannot be allocated (`lua_cli_audit50.read_secret_scrub_on_oom`), and a raising
  `P.preset_check` extraction frees the partial manifest and leaves the registry, the stack
  and later extractions as they were (`buildctx_audit50.preset_check_raise_*`).

## [0.23.1] - 2026-11-21

Audit round 50's fixes, mostly in the TypeScript tooling 0.23.0 added. The High: the type check
ran the compiler with only `--noEmit`, so a cloned repository's `tsconfig.json` could write
files anywhere through `tsBuildInfoFile` / `generateTrace`. TypeScript erasure that would
change what code means is now refused, `ctx.stdin:read_secret` puts echo back on when a signal
arrives, and stdlib and tooling Lows are fixed. New: `ctx.stdin:read_secret` / `readSecret` (platform
gap 4) and a coded `denied` refusal for a host `manifest.hosts` does not admit (gap 3). No
upgrade notes.

### Security

- The TypeScript type check no longer lets the app's `tsconfig.json` write files (audit 50, High,
  A2). `hull dev` (by default, whenever the app has a `tsconfig.json` and `tsc` / `tsgo` is on
  PATH) and `hull check --types` ran the compiler with `--noEmit`, which does not stop
  `incremental` / `composite` writing a `.tsbuildinfo` to any `tsBuildInfoFile` path, or
  `generateTrace` writing a trace directory anywhere. A cloned repository's config could write
  over a file such as a shell startup file, with file names it chose inside it, as the user and
  outside every sandbox. Every compiler run now also gets `--incremental false --composite false
  --tsBuildInfoFile null --generateTrace null` (`HL_TYPE_CHECK_ARGS` in
  `shared/type_check.h`), which the command line holds over the config, on TypeScript 5 and 7.
  Covered by `tests/e2e_check_types.sh` (`check_types_audit50.no_write_outside`, with the real
  compiler) and `tests/e2e_dev_types.sh`.
- TypeScript erasure no longer changes what code means (audit 50, #1166). Hull erases types by
  blanking them, and a few constructs then read differently from what tsc emits; they are now
  refused (`ts.unsupported`) instead: an `as` / `satisfies` whose removal would regroup the
  expression (`price + tax as number * qty` became `price + tax * qty`), an operator starting
  with `>` after type arguments (`a < b >>> c` became a shift; tsc reads a comparison), a regex
  or `/` inside an ambient body or a bracketed type (a regex holding `}` ended a `declare module`
  early, and the code after it ran), `as const |` / `&` and an assignment after an asserted
  type, and `global` followed by a declaration on the next line. `??` mixed with `||` / `&&`
  without parentheses is a syntax error, as in JS. JSDoc tag trimming is linear, left-deep
  binary chains count against the parser's depth limit, and a stack-limit failure says the
  source nests too deeply.
- Stdlib (audit 50, #1164): `hull/pwned` raises when `manifest.hosts` refuses the HIBP endpoint
  (it failed open when the allowlist denied it through an unset `$VAR`, a CIDR or a glob);
  `retry.run` re-raises a `denied` error at once instead of retrying it; sftp `list()` takes a
  byte cap, `max_bytes` / `maxBytes` (default 16 MiB; past it the handle is closed and
  `too_large` returned); a ratelimit sweep at the cap sheds down to 90% of the cap; a closed
  JS MappedBuffer's `close()` / `length` leave no pending exception; `hl_cap_fs_validate`
  refuses a `.hull` first component; a raise inside the build context's preset check restores
  the manifest it swapped. `hull._refusal` / `hull:_refusal` gain `is_denied` / `isDenied`.
- Tooling (audit 50, #1165): build-plugin text is printed on one line by every command that
  runs the pipeline; the tool VM's JSON output escapes DEL and C1 controls; `hull agent
  validate` / `template` / `compute-call` and MCP `hull_validate` / `hull_compute_call` open
  app files without following a symlink and without blocking on a FIFO (a planted FIFO hung
  them; a file reached through a symlink is now refused); `--verify-sig` runs no build pipeline
  (a planted `hull.build.json` ran a cloned tree's plugins before the generation was refused);
  the pipeline child is not handed the `hull dev` session key.
- `ctx.stdin:read_secret` / `readSecret` and the plugin spawn (audit 50, #1167): echo is put
  back on when a signal kills or stops the process while it is off (SIGINT, SIGTERM, SIGHUP,
  SIGQUIT, SIGPIPE, SIGALRM, and SIGTSTP / SIGTTIN / SIGTTOU, after which echo goes off again
  and the read goes on), the prompt is charged to the run's budget, and the Lua line buffer is
  scrubbed before an out-of-memory raise. A Lua ws-client callback is a run of its own, so it
  cannot read app.main's stdin while main is parked. On Linux without `close_range` the
  spawned plugin child closes every inherited descriptor (the fallback stopped at fd 4096), a
  failed `execve` is reported as an error again, and a channel on fd 0-2 survives the child's
  stdio setup.

### Added

- `ctx.stdin:read_secret(prompt)` (Lua) / `ctx.stdin.readSecret(prompt)` (JS) in `app.main`
  read one line the way `getpass` does (platform gap 4, found by hscli, whose `login` showed
  the pasted key): on a terminal the prompt goes to stderr, echo is off while the line is
  typed, and the terminal's settings are put back before it returns; from a pipe it reads one
  line with no prompt and no terminal call. nil / null at end of input; a SIGINT / SIGTERM
  while it waits raises / throws `interrupted` with echo back on. On macOS the sandbox gives a
  terminal stdin one new rule, its settings ioctls only (TIOCGETA / TIOCSETA / TIOCSETAW /
  TIOCSETAF, no TIOCSTI, no read or write grant); Linux and OpenBSD already had the `tty`
  promise. `test.run_main`'s stdin feeds it a line. Covered by `tests/e2e_read_secret.sh`
  (`make e2e-read-secret`, in CI) and `test_sandbox_grant`'s `sandbox_tty` case.
- A host `manifest.hosts` does not admit is now refused with a code (platform gap 3, found by
  hscli). `http.fetch` / `http.async.*`, the synchronous `http.*` calls and `ws.connect` failed
  with `http.fetch: failed to start request` / `http.get failed: ...` / `host not in
  allowlist`, the first two the text a refused connection or a DNS failure gives, so an app
  could not tell "the manifest said no" from "the network said no". They now raise (Lua)
  `"[hull:denied] <call>: host '<host>' is not in manifest.hosts"` and throw (JS) an `Error`
  with an own `code` `"denied"` and an own `host`; when an allowlist entry is a `"$VAR"` whose
  variable is unset or empty the message names it. `denied` is not an admission refusal: Lua's
  internal `hull._refusal` now reports only `wait_refused` / `busy`, as the JS one did, so
  `outbox.flush` counts a denied delivery as a failed attempt in both runtimes. Covered by
  `tests/e2e_host_denied.sh` (`make e2e-host-denied`, in CI) and `test_http`'s `host.url_denied`.

## [0.23.0] - 2026-11-20

TypeScript apps and build plugins. An app's entry and modules may be `.ts` (types erased by the
build pipeline, from source and in `hull build`), `hull new` / `hull init --runtime ts` scaffold
one, `hull check --types` and `hull dev` type-check it with the installed compiler, and two
TypeScript examples ship. Build plugins (`hull.build.json`, `hull plugins list|run`) run before an
app loads and before every `hull dev` reload. Then audit round 49's fixes (1 High, 2 Medium, the
rest Low), Windows fixes for `fs.write`, drive letters and dev sessions, and log timestamps that stay in local time. A
minor release for the new surface. No upgrade notes: everything that changes behaviour here is
new in this release (`hull dev` type-checks only an app with a `tsconfig.json`, and uses the
app's own compiler only under `hull dev --types`).

### Security

- On Linux, a build plugin (and the GPU compile helper) no longer inherits the descriptors its
  parent holds without close-on-exec (audit 49). `posix_spawn` there has no close-by-default,
  unlike Apple's spawn, so a plugin - a cloned repository's code, under Landlock - could read
  or write through a descriptor the build host had open. `hl_chan_spawn_env` now forks and, in
  the child, closes every descriptor from 4 on before it executes the program.
- Files a build plugin generates now get the checks a committed file of the same name gets
  (audit 49): `hull build` embedded a generated `compute/*.aot.*`, AOT bytes under a generated
  `compute/*.wasm` name and a generated `shaders/*.wgsl` without the committed-AOT rule, the
  compute module name rule or the shader check, so a cloned tree's plugin could have native
  AOT code embedded and signed by a plain `hull build`. A generated `compute/*.aot.*` is now
  left out and AOT bytes under a `.wasm` name fail the build unless `--trust-prebuilt-aot`,
  generated shaders go through the same shader check, a nested generated migration is skipped
  as a committed one is, and only the file kinds the asset directory walks take are embedded.
  The build names every generated file it embeds.
- A Lua app's manifest is now read with the pipeline generation, as a JavaScript app's is
  (audit 49): a plugin-generated `app.lua` or module ran, while `hull manifest`, `hull modules
  list`, `hull check`, `hull deploy`, the build's composition and the manifest `hull build
  --sign` signs were read from the shadowed source.
- **Build plugin channel (audit 49).** A transform error longer than 64 KiB is now cut to 4
  KiB on a UTF-8 boundary and reported (`plugin_failed`); before, the DONE frame was never
  sent and the host waited out `action_ms` (120 s) and reported `plugin_timeout`. A plugin
  value is bounded by item count (2^18 values, containers included) in both the encoder and
  the frame check, so a small DAG of shared tables can no longer decode into millions of
  tables and exhaust the tool VM; a frame whose decode still raises fails that plugin
  (`plugin_protocol`) instead of aborting `hull plugins run`, and the Lua decode frees the
  frame before the error propagates. `hull plugins run` escapes a plugin's error, diagnostic
  and output text, so a newline in it can no longer forge output lines. An argument one level
  past the host's depth limit is refused in the plugin as `too_deep` instead of killing it as
  `plugin_protocol`. `hull.buildctx._fs.open` and `_store.open` check their root against the
  tool sandbox allowlist. A Lua transform that raises `nil` or `false` now fails its action
  (it was committed as a success), and a JavaScript transform that throws a value whose
  `toString` or `message` getter throws still reports the failure.
- `hull dev` no longer runs the app's own `node_modules/.bin/tsgo` or `tsc` unless asked
  (audit 49, High, A2). The type check added in this release looked there first, by default,
  so `hull dev` on a cloned repository with a `tsconfig.json` ran whatever executable the
  repository shipped at that path, as the user and outside every sandbox. It now uses `tsgo`
  or `tsc` on PATH, never one that resolves inside the app tree, and the app's own compiler
  only with the new `hull dev --types` - the explicit request `hull check --types` already
  made. Without it, a repository that has only its own compiler gets a one-line hint. Also,
  `.hull/types.json` is written terminal-safe (DEL and C1 as `\u00NN`): a diagnostic quoting
  such a character made `hull agent errors` report the genuine file as not Hull's. Covered by
  `tests/e2e_dev_types.sh` (`dev_audit49.*`).

### Added

- `hull dev --tui` runs the type check after each reload, as `hull dev` does: the
  diagnostics go into the log pane and the status line shows the summary (`types:
  checking`, `types: no errors`, `types: 2 errors`); `--types` admits the app's own
  `node_modules/.bin` compiler, as for `hull dev`, and `--no-types` turns it off. The TUI
  runs in the tool VM, whose sandbox grants the app directory no execute, so the compiler is
  run by a process forked before that sandbox applies, told to check after each respawn.
  `tests/e2e_tui.sh` covers it with a stand-in compiler.
- `hull dev` type-checks the app after each reload, when it has a `tsconfig.json` and a
  TypeScript compiler is installed (the lookup `hull check --types` uses): one `--noEmit
  --pretty false -p <app>` in the background, stopped by the next edit, never holding up or
  deciding a reload. The diagnostics are summarised on stderr; under `--agent` they go to
  `.hull/types.json`, MAC'd under the session key like the other sidecars, and `hull agent
  errors` / MCP `hull_errors` serve them as `types` (`status`, `diagnostics` of `{file, line,
  col, severity, code, message}`), a tampered file named under `types_ignored`. With no
  `tsconfig.json` nothing runs, with no compiler one line says so, and `--no-types` turns it
  off. Hull reads only the compiler's exit status and its diagnostic line (`FILE(LINE,COL):
  SEVERITY CODE: MESSAGE`, the same in tsc and tsgo), keeping a line of another shape as
  text; the compiler does not inherit the dev-session key. The compiler lookup and the line
  parser are `shared/type_check.c`, shared with `hull check --types` (unit test
  `test_type_check`), and `tests/e2e_dev_types.sh` (`make e2e-dev-types`, in CI) runs `hull
  dev --agent` with a stand-in compiler.
- `hull check --types [app_dir]` type-checks a TypeScript (or typed JavaScript) app before its
  other steps: the compiler runs over the app's `tsconfig.json` and then `tests/tsconfig.json`
  (both written by `hull types`) with `--noEmit`, and a type error fails the check with the
  compiler's status. The compiler is the one already installed - the app's
  `node_modules/.bin/tsgo`, then `node_modules/.bin/tsc`, else `tsgo`, then `tsc`, on PATH;
  Hull ships none (docs/typescript_design.md §6, question 3, which no longer plans a
  re-published tsgo). `tsc` and `tsgo` join the tool spawn allowlist. `hull types`, `hull new
  --runtime ts` and `hull init --runtime ts` point at it, and `tests/e2e_check_types.sh` (`make
  e2e-check-types`, CI job `types`) covers the lookup order, the failures and a real run with
  the pinned compiler.
- Two TypeScript examples: `examples/rest_api_ts` (the task API of `examples/rest_api`) and
  `examples/cli_modular_ts` (the subcommand dispatcher of `examples/cli_modular`, which imports a
  command's `.ts` module by name at run time). `make check-types` type-checks them, `make
  hull-test-examples` runs their tests, and `tests/e2e_typescript_examples.sh` (`make
  e2e-typescript-examples`, in CI) takes copies through `hull types`, `hull test`, running from
  source, `hull manifest`, `hull deploy`, `hull build --sign`, `hull inspect` and `hull verify`.
- `hull new --runtime ts` and `hull init --runtime ts` scaffold a TypeScript app
  (docs/typescript_design.md §4.5): `app.ts` and `tests/test_*.ts` for `hull new`'s flat layout,
  `--cli`, `--type rest` and `--type cli` (`--type tui` stays Lua-only) and for `hull init`'s
  server, `--cli` and `--profile htmx` scaffolds, with the declarations for Hull's API,
  `tsconfig.json` and `tests/tsconfig.json` installed as `hull types` installs them. `hull init`
  detects an existing `app.ts` / `app.mts`, and refuses to add an entry beside one in another
  language. `make check-types` type-checks every scaffold with the pinned TypeScript. An import
  of a `.ts` file that does not exist is now "module not found", as for JavaScript, instead of
  "was not erased".
- `hull build` builds TypeScript apps, and any app with build plugins, from its pipeline
  generation (docs/typescript_design.md §4.4, docs/dev_pipeline_generations_design.md §6). The
  build runs the pipeline first, extracts the manifest with the generation installed, and
  embeds each generated file in place of the file of its name: a built TypeScript app runs its
  erased modules under their source names (`./app.ts`, `./lib/a.ts`), with no TypeScript on
  disk, and its stack traces name the `.ts` file and line. `hull build --sign` records in
  `package.sig` a signed `generated` map - each generated file's plugin, action key and source
  hash - and signs the embedded bytes in `files`, so `--verify-sig` checks the built binary as
  usual and `hull verify` checks each source file against its recorded hash. A generated file
  that is neither a module nor under an asset directory stops the build.
- TypeScript apps run from source (docs/typescript_design.md §4.3, §4.4): an app's entry may be
  `app.ts` or `app.mts`, which runs on the JavaScript runtime. Such an app runs its build
  pipeline whether or not it has a `hull.build.json`, so `hull app.ts`, `hull dev`, `hull test`,
  `hull agent` and `hull mcp` load the erased modules from the pipeline generation under their
  source names: imports name the file as written (`./lib/a.ts`), and a stack trace names the
  `.ts` file with its line and column. `hull test` also runs `tests/test_*.ts` / `test_*.mts`.
  A TypeScript module the pipeline did not erase is refused rather than run as JavaScript (a
  `.js` entry importing one needs a `hull.build.json`), and an `app.ts` beside `app.js`,
  `app.lua` or `app.mts` is refused as ambiguous wherever Hull looks for an app's entry. `hull
  dev` keeps serving its last good build while an edit is refused.
- TypeScript erasure through the build pipeline (docs/typescript_design.md §4.1, §4.2;
  docs/buildcontext_design.md §13.8): the bundled build plugin `stdlib:ts-erase@1` runs on the
  Hull route `typescript-erasure` over every analyzed `.ts` / `.mts` file of an app and writes
  each file's erased JavaScript as a generated output named for it, every type byte a space, so
  offsets, lines and columns are unchanged. The erasure is the host's: the plugin asks for
  `ctx.source.erasedSource(unit)` (Lua `erased_source`), which the frontend session project
  discovery analyzed the file in answers from the bytes it analyzed, as `{ bytes, refusals }`. A
  refused construct names its file and position and stops the pipeline. The plugin is embedded
  in the hull binary (`stdlib/plugins/ts_erase/`) and its implementation - the hull version and
  its files - is part of every action key. `hull plugins run` / `generation` on a TypeScript app
  now erase it.
- BuildContext checkpoint 6, the explicit routes (docs/buildcontext_design.md §13.7): a bundled
  build plugin runs only on a Hull-defined route, active whenever its input exists. A route of
  unit `module` hands its plugin every analyzed source file of its language, whole (`kind =
  "module"`, named `./<path>`, carrying the SHA-256 of the bytes discovery analyzed), with no
  workspace grants, and claims `module:<language>` - a kind no application plugin can claim, so
  an app plugin cannot replace or shadow a route. A new planner (`hull.buildctx.plan`) orders a
  pipeline run: the routes, by id, then the application plugins in `hull.build.json`'s order;
  the action key names the route. Registration refuses a bundled plugin on no route, a route
  naming no bundled plugin or a language its plugin does not take. The first route is TypeScript
  erasure (below). `hull plugins list` prints a plugin's claims from the registry and
  marks a bundled one.
- Pipeline generations, the pipeline side (checkpoint G2, docs/dev_pipeline_generations_design.md
  §9.2): an app run from source whose directory holds a `hull.build.json` runs its build
  plugins before it loads - `hull app.*`, `hull test`, `hull agent` and `hull mcp` spawn the
  pipeline (`hull plugins generation`), and every generated output becomes the app file it
  names; a failed pipeline stops the app. `hull dev` runs the pipeline before every (re)spawn
  and hands the new child its generation; when the pipeline fails the running app keeps its
  last good build (reported on stderr and, under `--agent`, in `.hull/last_error.json`), and
  the paths the plugins observed are watched too. The inventory demonstration plugin can
  generate `inventory.json` (config `module`).
- Pipeline generations, the app side (checkpoint G1, docs/dev_pipeline_generations_design.md):
  an app run from source (`hull app.*`, `hull dev`'s child, `hull test`, `hull agent`, `hull mcp`)
  takes a pipeline generation its parent hands it on the descriptor `HULL_GENERATION_FD` names -
  read whole and closed before any app code runs - checks every payload against its manifest's
  SHA-256, and installs the result as a sealed, read-only overlay. Every development loader (the
  entry, Lua `require` / JS `import`, templates, static files, migrations, shaders, compute
  modules) asks the overlay first and, on a hit, loads its bytes and never the file it shadows. A
  payload that fails its hash, a bad entry name or a descriptor that is not one stops the app (the
  shadowed sources never run); a built binary ignores the descriptor and `--verify-sig` refuses a
  generation. Nothing produces a generation yet (G2 wires the pipeline). New invariant lint
  INV-14: every development disk loader consults the overlay before the disk.
- Build pipeline, internal (BuildContext checkpoint 2, docs/buildcontext_design.md §13.2): a
  BuildAction's outputs and committed result - bounded in-memory staging of blobs and file trees,
  declared generated outputs and artifacts, diagnostics (an error refuses the action), a
  canonical result installed atomically under the action key, and a lookup that answers a result
  only while its inputs still hold and every payload is present. The store is the blob store with
  every entry sealed under the tool key (`hull.buildctx._store`). The sealed cache put now
  reports failure and accepts an empty payload; `tool.blob_store_put_from` reports it too.
- Build pipeline, internal (BuildContext checkpoint 1, docs/buildcontext_design.md §13.1): the
  BuildAction core, in Lua tool code (`hull.buildctx.action`) over one small native binding
  (`hull.buildctx._fs`, the grants compiled and read through the shipped fs policy) - the action
  state machine, recorded and repeatable read / stat / list observations, limits, cancellation,
  a canonical dependency manifest and its revalidation (content and type decide freshness, never
  mtime). Nothing in `hull` uses it yet: it is the first step toward running TypeScript
  (docs/typescript_design.md §1).
- Build plugins, plugin side (BuildContext checkpoint 5, docs/buildcontext_design.md §13.3): a
  Hull app whose manifest declares `hull/build-plugin@1` gets `app.transform(fn)`, in Lua and
  JavaScript. Run by a build host with a channel on fd 3 (`HULL_BUILD_PLUGIN_FD=3`, taken before
  app code runs), it serves the host's actions one at a time, each a run of its own; every ctx
  call (`ctx.inputs`, `ctx.outputs`, `ctx.diagnostics`, `ctx.source`) is one request the host
  answers. The manifest preset admits no capability section and only pure modules. The host side
  (the runner, `hull.build.json`) comes next; nothing in `hull build` runs a plugin yet.
- Build plugins, host side (BuildContext checkpoint 5, docs/buildcontext_design.md §13.4): the
  build host's runner spawns a plugin (the hull binary, `-d :memory:` so nothing is written to the
  plugin's directory), serves its ctx calls into a BuildAction, then prepares and commits it; one
  process serves a run's actions, and one that crashes, misses the action's deadline or breaks the
  protocol aborts its action and is replaced. Registration reads `hull.build.json` (strict;
  plugin directories inside the app, through no link, not into `.hull`), each plugin's manifest
  through the extraction child, the preset (the runner's own check), its `build_plugin`
  descriptor and its configuration, and gives each an identity (`app:<path>#<sha256>` over every
  file of its directory, `stdlib:<id>@<major>` for a bundled one). Lua and JavaScript plugins
  commit byte-identical results. Tool code (`hull.buildctx.plugin`, `hull.buildctx.registry`)
  over one more small native binding, `hull.buildctx._plugin`; nothing in `hull build` runs it
  yet.
- `hull plugins list|run [app_dir] [--json]` (docs/buildcontext_design.md §13.5): list the build
  plugins `hull.build.json` registers, and run each source plugin over its selection - the
  annotated declarations project discovery finds in the languages and annotations it claims, in
  one language-neutral shape - committing the result to the new `build-results` cache kind
  (sealed under the tool key; reused while its inputs hold, `HULL_NO_BUILD_CACHE` to run again).
  `hull build` leaves a plugin directory's sources out of the app. A demonstration inventory
  plugin, written in Lua and in JavaScript, commits byte-identical results over the same app
  written in Lua and in JavaScript (`make e2e-plugins`).
- `test.run_transform(spec)` (JS `test.runTransform`): `hull test` of a build plugin runs its
  transform against an in-memory stub host - inputs, units and configuration from the spec, the
  outputs, diagnostics and error it produced returned (docs/buildcontext_design.md §13.6). The
  app's `hull test` and project discovery (`hull agent inspect`) now leave the plugin directories
  `hull.build.json` names out; a plugin's tests run with `hull test <plugin dir>`.
- Build pipeline, internal (BuildContext, docs/buildcontext_design.md §9.1): the pieces a build
  plugin's channel is made of. `shared/child_channel` - a helper process on one inherited socket
  (spawn with fd 3 and a filtered environment, length-framed messages under deadlines, reap) -
  is the GPU compile helper's code moved out of `cap/gpu_helper.c`, which now uses it, unchanged.
  `shared/plain_value` is the value encoding (nil, booleans, int64, text, bytes, arrays and maps
  with text keys; canonical, bounded, checked whole before it is read), with a Lua and a QuickJS
  walker that run no app code (raw reads, own data properties; a Proxy, a getter, a metatable or a
  float is refused) and encode the same value to the same bytes. Fuzzed by `fuzz_plain_value`.
  Nothing uses the encoding yet.
- Project discovery reads TypeScript: `.ts` and `.mts` sources go to a `typescript` frontend (the
  JS parser's TypeScript mode, in the same tooling session), so `hull agent inspect` and `hull
  dev --agent` report their declarations and JSDoc annotations, and a construct Hull refuses
  (`enum`, ...) as a `ts.unsupported` error on its file. `.tsx` and `.cts` are known but not
  analyzed: each is reported unsupported with the reason, and the generation is incomplete. The
  frontend summary lists them apart, as `unsupported_extensions`. The analyzer gains
  `analyze.type_erasure(disc, path)` on a retained discovery (the erasable spans and the
  refusals of one source; unsupported for other frontends), and `tool.frontend_analyze` takes
  the parser mode. `hull dev` also reloads when a `.ts` / `.mts` file changes. A refused
  declaration (`enum`, `namespace`, ...) is read whole, so its refusal is its only diagnostic:
  its body is no longer parsed as JavaScript, which added `js.syntax` errors after it.
- Tests: the JS frontend's JS-mode output is held fixed while the TypeScript mode is built.
  `test_js_golden` compares the lex, parse and scope output of a frozen input set (the Test262
  subset and hand-written edge cases) with a committed snapshot, and
  `scripts/js_frontend_diff.sh` (`make js-frontend-diff`, run by CI on a PR that touches the
  frontend) compares the output over the repo JS between the PR's base and its head. A difference
  passes only for an input whose snapshot line the PR regenerated (`make js-frontend-golden`).
- JS frontend, internal: a TypeScript mode for the parser (`parse(bytes, { lang: "ts" })`;
  `lang` defaults to `"js"`, is never chosen from a file's extension, and any other value is
  refused rather than read as JS), the lexer's `splitGreater()`, and
  `hull:source:ts_erase` (`typeErasure` / `erase`: span bytes become spaces, CR and LF are kept,
  a span holding U+2028 / U+2029 is refused). Not reachable from any command yet. The type
  grammar (`hull:source:ts_types`) erases annotations (variables, parameters, arrow and
  async-arrow parameters, returns, class fields), optional `?`, definite `!`, `as` / `as const` /
  `satisfies` and non-null `!`; type tokens never move a node's range, so the TS-mode AST is the
  JS-mode AST of the erased bytes. Whole declarations in a statement list erase to nothing:
  `interface`, `type`, `declare` const / let / var / function, `import type` / `export type` and
  their `export` forms, and inline `type` import / export specifiers (with their comma). Generics
  erase: type parameters on functions, classes, methods and arrows (`<T>(x: T) => x`, `async
  <T>(x) => x`), and type arguments after a callee, a `new` callee, a `?.`, a tag and a heritage
  class (`f<T>(x)`, `new Map<K, V>()`, `` tag<T>`s` ``, `f<T>;`, `extends Base<T>`). A `<` after
  an expression is read as type arguments by TypeScript's rule (what can follow the `>`) and stays
  a comparison otherwise; each attempt is rewound in full, the lexer included, and the rewound
  tokens are bounded per file (past the bound the construct is refused). An async arrow whose
  type parameters end a line (`async <T>` LF `(x) => x`) is refused: erased, it is not one.
  Classes and overloads erase: `abstract class`, `implements`, member modifiers (`public`,
  `private`, `protected`, `readonly`, `override`), members that are types only (`abstract` and
  `declare` members, index signatures), overload signatures of a function in a statement list or
  of a class method or constructor, and a first `this` parameter with its comma. So do the
  remaining `declare` forms (`declare class`, `declare abstract class`, `declare enum` / `const
  enum`, `declare namespace`, `declare module "m"` with or without a body, `declare global`,
  `declare interface` / `type`, also after `export`; the body is skipped as one balanced group)
  and `import type X = require("m")`. `declare module N {}`, the deprecated spelling of a
  namespace, is refused, as Node refuses it. JSDoc
  attaches as it does over the erased bytes. Every other TypeScript construct is refused with
  `ts.unsupported`, as is a line break between an arrow's types and its `=>`, a line after an
  `as` / `satisfies` type that would continue the expression (`x as T` / `[1].f()`), and an erased
  declaration that would let the line after it continue the statement before it (`x` /
  `type T = A` / `(y)`) or hand it a `;` (`x` / `interface I {}` / `;`). `test_js_typescript`
  checks that valid JavaScript parses identically in TS mode, and runs the TypeScript corpus
  (`tests/fixtures/ts_frontend`): every accepted file erases byte-safely, parses as JavaScript to
  the same AST, compiles in QuickJS and matches its expected `.js`; every refused file matches its
  expected refusals. The JS parser fuzzer gains a TypeScript leg (`fuzz-js-source`, the first
  input byte's bit 2): spans sorted and in range, and a clean unit erases to JavaScript that
  parses cleanly to the same AST.
- Tests: the TypeScript corpus is cross-checked against Node's `module.stripTypeScriptTypes()`
  (`make check-ts-node`, CI job `types` on Node 22.22.0): Node's output for every accepted file
  equals the expected `.js` byte for byte, except that Node blanks a non-ASCII character with
  one whitespace character of the same length (Hull: a space per byte) and writes a `;` where it
  erases a statement; every file Node refuses, Hull refuses too, and the refused files Node
  strips are listed with the reason.

### Fixed

- Templates: a loop variable bound to a function now renders nothing, as a dot path has since
  audit 26. `{% for it in list %}{{ it }}` and the value of `{% for k, v in obj %}` printed
  `function: 0x...` (a heap address) in Lua and the function's whole source text in JS; the
  same holds for a filter's input and `{% if %}` (audit 49).
- `hull/search`: snippet / highlight markers are drawn per query (a random token from
  `randomblob`), not the fixed U+E000-U+E002 sentinels, so indexed text holding those code
  points no longer gets the app's `before` / `after` / `ellipsis` markup where its author
  placed them (audit 49).
- TypeScript erasure ran different JavaScript from what tsc emits for an arrow function with a
  return type and untyped parameters inside a conditional's consequent within a `case` test
  (`case c ? (x = 0): number => 1 : w:`, and the `async (x): T => 1` form). Hull read `(x =
  0)` as the consequent and ended the clause at the leftover `:`, making `w` a label. It now
  reads the arrow the way TypeScript does: as an arrow when its list is a parameter list and a
  `:` follows it. An arrow that reaches that `:` with a diagnostic on the way is refused with
  `ts.unsupported` (audit 49).
- A statement starting with a regular expression right after an erased declaration (`type`,
  `interface`, `declare`, `import type`) that ended without `;` is no longer refused as
  `js.syntax`. An `import type` ended by automatic semicolon insertion no longer makes the
  statement before it count as ended that way (audit 49).
- `gpu.async.compile` / `gpu.async.load`: a finisher that reached its deadline just as the
  compile thread finished could abandon the job (without the device mutex) while the first
  holder of the device mutex was installing its pipeline, so the device cache kept a released
  pipeline (used by the next dispatch, released again at teardown). The settle now claims the
  job under its lock before it installs, and the abandon leaves a claimed job alone (audit
  49).
- Log timestamps no longer switch to UTC part-way through a process. libc reads the time
  zone file on the first `localtime()`, and the sandbox grants no zone file, so a process
  whose first log line came after the sandbox applied - an `app.main` program, a TypeScript
  app - wrote UTC from then on, while lines logged earlier (and every line under `--verbose`)
  were local time. Both sandbox phases and the tool sandbox now load the zone before they
  apply (`hl_sandbox_preload_tz`), granting nothing new. Covered by `tests/e2e_sandbox.sh`
  Test 10 (`TZ=Asia/Tokyo`).
- The commands that read an app's manifest without serving it now take every runtime's app.
  `hull modules list` looked for `app.lua` alone, so a JavaScript or TypeScript app failed
  with "no app.lua found" - and so did `hull check`, which starts there. `hull modules analyze`
  ran `app.js` through the Lua extractor (so it "skipped" every JavaScript app) and scanned no
  `.ts` / `.mts` file. `hull deploy` read only a Lua app's manifest, leaving a JavaScript app's
  `env` and `hosts` out of the generated configs. All of them, and `hull manifest`, now read the
  manifest through one function (`feature_compose.app_manifest`). `tests/e2e_manifest_readers.sh`
  (`make e2e-manifest-readers`) covers them on a Lua, a JavaScript and a TypeScript app, and
  `tests/e2e_deploy.sh`, which no make target or CI job ran, is now `make e2e-deploy` in CI.
- `hull modules analyze` now reports what the runtime would do. It compares the modules a source
  uses with the module resolver's set (the declarations, their dependencies, `hull/app`) rather
  than the declarations plus a stale intrinsic list: an undeclared `hull/log` or `hull/json`
  import passed it and then failed the app's load, and a `hull/db` admitted as a declared
  module's dependency was reported undeclared. The `app` methods a module adds count as using it
  (`app.get` / `post` / `use` / `router` / ... `hull/http-server`, `app.every` / `daily`
  `hull/timers`, `app.sse`, `app.ws`), so a declared `hull/http-server` is no longer "never
  imported" and an `app.get` without it is reported. Names with a hyphen (`hull.http-client`,
  `hull:web:ws-server`) and a paren-less `require "hull.x"` are read, a TypeScript `import type`
  is not a use, a sub-module import counts for its registered module, and `gpu` / `tui` apps
  resolve on a hull without those subsystems (`hull build` composes them). The read-only
  manifest commands keep a manifest declared before the app's top level raises, as `hull build`
  does: `hull manifest examples/todo` failed on its top-level `session.init()`.
- TypeScript apps through the tooling, found by the TypeScript examples:
  - `hull build` embedded every `.d.ts` file under the app as an erased module - the 80-odd
    declarations `hull types` installs under `types/`, signed and embedded in every built
    TypeScript app. Project discovery now skips declaration files (`.d.ts`, `.d.mts`,
    `.d.cts`): they hold only types, so nothing is erased, analyzed or embedded for them.
  - `hull inspect` reported the application layer INVALID for every app built through the
    pipeline (a TypeScript app, or one with build plugins): it rebuilt the signed payload
    without the `generated` map `hull build --sign` signs. `hull build`, `hull verify` and
    `hull inspect` now take the payload from one function (`hull.app_sig`).
  - `hull manifest` and `hull deploy` found no `app.ts` / `app.mts` ("no app.lua or app.js
    found"). Both now find a TypeScript entry and refuse one beside another entry, as every
    runner does (through `tool.app_entry_ts`, over the C rule), and `hull manifest` runs the
    build pipeline first, so the entry is evaluated from its erased modules.
- `hull new --type rest` and `hull init --profile htmx` scaffold working database code again:
  their models, app and tests called `db.query` / `db.exec` on the `hull/db` module, which since
  the handles-only API has no query methods, so every route that touched the database answered
  500 - two of the REST scaffold's four tests and all eight of the htmx scaffold's failed, in
  both runtimes. They now use `db.default()`, as `examples/rest_api_modular` does.
  `tests/e2e_test_cli.sh` runs `hull test` on the REST, htmx and flat server scaffolds too, and
  `make hull-test-examples` (CI) runs `examples/rest_api_modular`.
- `hull new` / `hull init` take `--runtime=js` (and `hull new --type=cli`): an option with `=`
  was skipped as unknown, so `hull init myapp --runtime=js` - the spelling the agent quickstarts
  use - scaffolded a Lua app without a word. An option either command does not take, or one
  missing its value, is now an error, and a refused run removes the directory it made for its
  target (`hull new app --runtiem js` used to leave an empty `js/`).
- An app whose own path has a directory named `build`, `vendor`, `node_modules`, `.git` or
  `.hull` (`~/build/myapp`) is analyzed again: source discovery excluded a file when ANY segment
  of its path had such a name, the app root's ancestors included, so `hull analyze /abs/path`
  scanned no files, `hull agent inspect` found no sources, and a TypeScript app there was never
  erased ("is TypeScript and was not erased by the build pipeline"). Only directories below the
  app root are excluded now.
- The test `hull new --type tui` scaffolds (and `examples/tui_modular`'s) loads its view again:
  it required `./../../views/menu`, a path relative to the test file, but a Lua test file's
  `require` resolves from the app root, so the test failed with "module not found". It now
  requires `./views/menu`, and `make hull-test-examples` (CI) runs `examples/tui_modular`.
- `hull test` / `hull agent test` of a JavaScript app named by an absolute path through a
  symbolic link (`/var/...` on macOS, which is `/private/var/...`) no longer fails a test file's
  relative import with "module not found". The test runner finds test files under the canonical
  app directory, but the entry's directory was left as named, so the import resolved outside the
  app. An absolute entry's directory is now made canonical as a relative one's is. Covered by
  `make e2e-test-harness`.
- A build plugin now runs on the `app.main` runner too (a hull built without the HTTP server,
  `HL_ENABLE_HTTP=0`): it took no channel from `HULL_BUILD_PLUGIN_FD` and applied no manifest
  preset, so `app.transform` reported no build host and a refused manifest still started. It now
  takes the channel before any app code runs and refuses a manifest outside the preset, as the
  server runner does. Covered by `make e2e-build-plugin` in the pure-compute flavor job.
- `hull dev` reloads when a `.mjs` or `.cjs` file changes. Project discovery reads both as
  JavaScript, but the watcher looked only at `.js`, so `hull dev --agent` did not publish a new
  generation for an edit to one.
- JS source analysis (`hull agent inspect`, `hull dev --agent`): `export async function f() {}`
  is no longer a syntax error, and `export default async function g() {}` is a function
  declaration, its name bound in the module, rather than an expression.
- JS source analysis (`hull agent inspect`, `hull dev --agent`): a class field named `static`,
  `get`, `set` or `async` as the body's last member with no `;` (`class C { get }`) is no
  longer a syntax error, and a template on the line after an expression is that expression's
  tagged template (`tag` LF `` `s` ``) rather than a separate statement, as JavaScript reads it.
- JS source analysis (`hull agent inspect`, `hull dev --agent`): an identifier named like an
  `Object.prototype` member is no longer an operator. After a line without `;`, a line starting
  with `toString(...)` or `constructor` parsed as a binary expression with that name as its
  operator, with no diagnostic, and a class member named `constructor` after a field without
  `;` was a syntax error. A JSDoc tag named `@constructor` (or `@toString`, `@__proto__`) is
  now indexed in `annotations` like any other tag.
- JS source analysis (`hull agent inspect`, `hull dev --agent`): an arrow function whose
  parameter list ends in a comma (`(a, b,) => a`, valid since ES2017) is no longer a syntax
  error. A parenthesized expression ending in a comma (`(a, b,)`) still is.
- JS source analysis (`hull agent inspect`, `hull dev --agent`): an import with a default
  binding and no comma before `{ ... }` or `* as` (`import type { T } from "m"`,
  `import a * as n from "m"`), a trailing comma after the default binding
  (`import a, from "m"`) and a namespace import without `as` are now syntax errors, as the
  grammar has them; they parsed cleanly before. QuickJS itself accepts the trailing-comma form,
  so the conformance oracle lists it as a documented divergence.
- `fs.write` on Windows (a cosmo build): a file it created was left read-only, so the next
  `fs.write`, `blob` write or `tar.extract` over it failed with `write_failed`. Since 0.18.3 a
  new file's bits came from the process umask applied by hand, which on Windows only shapes the
  `st_mode` cosmo makes up and could leave no owner write bit. A new file is 0644 there again, as
  an `open(O_CREAT, 0644)` gives it.
- Windows (a cosmo build): a path with a lower-case drive letter (`/d/app`, `d:/app`) and the
  same path with an upper-case one were two directories to Hull, so a `-d D:/...` database, the
  app's `.hull` and the dev-session records split in two. The drive letter is upper-cased
  wherever a path is made canonical. A `-d` drive path (`D:/data/app.db`) was taken as relative,
  and the internal database landed under the working directory.
- Windows: a dev session's records and `hull agent inspect` / `errors` / `status` now tell a
  live supervisor from a gone one (`OpenProcess` / `GetExitCodeProcess`; `kill(pid, 0)` ends the
  process there), where they skipped the check before.
- SQLite: reading the schema at open retries for about 2 s when another process holds a lock on
  the file, instead of failing the open (`could not read schema`). On Windows a database stays in
  rollback-journal mode: several processes sharing one WAL database there stalled on
  `SQLITE_PROTOCOL`.

## [0.22.2] - 2026-11-15

One fix from audit round 47, Low: `hull types` no longer removes a shipped declaration a record
entry names in another letter case, and a FIFO planted under `types/` no longer hangs it. Audit
round 48 (a review of the round 47 fixes) found nothing. No upgrade notes.

### Fixed

- `hull types` (audit 47): a record entry naming a shipped file in another letter case
  (`hull/Core.d.ts`) no longer removes the shipped `hull/core.d.ts` as stale on a
  case-insensitive file system. A FIFO planted under `types/` no longer hangs `hull types`,
  `--check` or `--force`: `tool.sha256_file` and `tool.write_file` open without waiting and take
  regular files only, as `tool.read_file` does.

## [0.22.1] - 2026-11-14

Fixes from audit round 46, none above Low: DuckDB statements whose work DuckDB's own threads run
are charged their wall time, a `gpu.devices` list naming no valid device fails closed, and
`hull types` touches only files it wrote. Read the upgrade notes: both runtime changes can refuse
an app that ran before.

### Upgrade notes

- **DuckDB parallel queries cost about their wall time.** A query DuckDB spreads over its worker
  threads was charged a fixed 10000 units a task; it is now charged its wall time (a 300 ms
  parallel aggregate ~23M units, was ~14M), so with the default 100M budget a parallel DuckDB
  query running past about 1.5 s - in a request, `app.main` or a `db.async` op, which takes the
  submitting run's limit - now fails where it did not before. Raise `--max-instructions` for
  DuckDB-heavy apps. On a heavily loaded host the charge can run high, since the time the
  statement thread waits for DuckDB's workers is charged in full.
- **An invalid `gpu.devices` refuses `gpu.*`.** A `devices` list naming no valid device, or a
  value that is not a list (JS `devices: null` included), used to grant every device once
  `hull/gpu` was declared; `gpu.*` now refuses. Remove `devices` to use every device, or list
  valid indices.

### Fixed

- DuckDB (audit 46): a statement whose task one of DuckDB's own worker threads ran is charged its
  wall time, as one the statement thread runs is charged its CPU time; it was charged 10000 units a
  task, so a `db.async` op whose one long task a worker took ran ~57 s on a 100M budget instead of
  ~2 s. Parallel aggregates now cost about their wall time (a 300 ms one ~23M units, was ~14M). A
  handle whose reconnect failed after an abandoned statement no longer reports a transaction open
  for good (every wait in the app was refused); it connects again at its next call.

- GPU (audit 46): a `gpu.devices` list that names no valid device (`{ "zero" }`, or a value that
  is not a list) now refuses `gpu.*` on every entry point even when `modules` names `hull/gpu`;
  before, the module set alone admitted it and no device restriction applied, so the app got every
  device. That includes JS `gpu: { devices: null }` and any other `devices` value that is not a
  list: with `hull/gpu` declared it now refuses `gpu.*` where it used to grant every device.
  Serve, the `app.main` runner, `hull test` and `hull agent` take one decision
  (`hl_gpu_manifest_admit`), and for an app that sets `gpu.dynamic_shaders` without being
  admitted `hull/gpu` the opt-in is not raised and the shader compile helper is stopped. `gpu.buffer_copy` (Lua) /
  `gpu.bufferCopy` (JS) read the source size under a plain lock of the device mutex, blocking behind
  a `gpu.async` job past the run's deadline; it now waits in the same slices as every other `gpu.*`
  call and is refused `gpu_busy` once the run has stopped. A new invariant lint rule (INV-13) keeps
  every device-mutex lock on that path.

- `hull types` acts only on record entries it could have written (audit 46): a planted
  `types/hull/.hull-types` entry such as `../../victim/vcs/HEAD` made the stale-file removal
  delete a file outside `types/`; such entries are now ignored (and reported by `--check`). A
  write or removal through a symbolic link anywhere below `types/` is a conflict, no
  `tests/tsconfig.json` is written through a linked `tests/` (`--force` does not override a link,
  and the message says to remove it), and the "removed" count no longer counts a removal that
  failed; such a file stays in the record so the next run retries it. JS `test.eq` on BigInts,
  boxed ones included, reports its failure (`test.eq failed: ...`, values shown as `1n`) instead
  of throwing "Do not know how to serialize a BigInt".

## [0.22.0] - 2026-11-13

TypeScript declarations for the JavaScript API and a `hull types` command, then fixes: a DuckDB
statement stuck inside one execution task can no longer hold a server past every deadline and
SIGTERM, `hull/gpu` loads under `hull test`, `hull agent test` and a built `app.main` binary and on
a GPU build with no device, and `hull test` fixes in both runtimes. A minor release for the new
command. Read the upgrade notes: JS `test.eq` is stricter, and a DuckDB-backed process can now end
itself.

### Upgrade notes

- **JS `test.eq` is `===`.** `test.eq(0, null)`, `test.eq(1, true)`, `test.eq(null, undefined)`
  and strings that differ only after a NUL used to pass; a JS test relying on that now fails.
  Lua `test.eq` is unchanged.
- **A DuckDB statement still running 60 s after its run's deadline ends the process** (one FATAL
  line, exit status 75), so run a DuckDB-backed app under a supervisor that restarts it. The
  request itself is answered by its deadline + 500 ms. DuckDB work done on the statement thread
  is now charged to the run's instruction budget, so a request that runs long single-task
  queries (a substring search over large values) can hit the budget where it did not before.
- **`require("hull.gpu")` / `import { gpu } from "hull:gpu"` succeeds on a GPU build with no
  device**, with `gpu.available()` false. Code that took a successful `pcall(require, "hull.gpu")`
  to mean a device exists should test `gpu.available()`.

### Added

- **TypeScript declarations for Hull's JavaScript API, and `hull types`.** `.d.ts` files
  for every `hull:*` JavaScript module, the `app` intrinsic, the globals, the `app.main`
  context, the manifest and the `test` global ship in the hull binary. `hull types
  [app_dir]` installs them under `<app_dir>/types/`, plus a `tsconfig.json` where none
  exists, so an editor or `tsc --noEmit` type-checks a JavaScript app (`checkJs`).
  - A re-run after `hull update` replaces the files it wrote and removes ones no longer
    shipped. A file you edited is a conflict unless you pass `--force`.
  - `hull types --check` fails when the installed declarations differ from the
    hull binary's.
  - `make check-types` (CI job `types`) verifies the declarations with the pinned
    TypeScript compiler: a strict compile, a drift check against the running hull's
    exports, usage fixtures, and every example app type-checked as JavaScript.
  - Design: docs/typescript_design.md §2. Running TypeScript source itself is a later
    step.

### Fixed

- **A DuckDB statement could hold the event loop past every deadline and SIGTERM.**
  DuckDB looks at an interrupt only between execution tasks, and one task can run
  for any time: its substring search is quadratic, so `instr` / `strpos` /
  `contains` / `replace` / `LIKE '%x%'` over long values (600 KB: 3 s, 2 MB: 35 s,
  and a projection of 2048 rows is one task) ran far past the run's deadline,
  and constant folding did the same inside `duckdb_prepare`. Two servers spun at
  100% CPU inside `instr` for 12 days.
  - Under a run, a DuckDB statement now runs on the handle's own statement thread
    while the calling thread charges its tasks and asks the run every 5 ms. 500 ms
    after the run trips, a statement still running is abandoned: the call fails,
    the statement keeps its thread and connection (dropped, its writes rolled back,
    once it ends), and the handle continues on a new connection. A request whose
    statement never ends is answered by its deadline + 500 ms at the latest (the
    2 MB `instr` took 35.4 s before), and SIGTERM exits at once.
  - Inside a transaction, an abandoned statement takes the transaction with it:
    every call but the app's `ROLLBACK` is refused until then.
  - An abandoned statement still running 60 s later ends the process (one FATAL
    line, exit status 75), as `--vm-thread`'s ceiling does, so a supervisor
    restarts it: nothing in-process can stop the statement, and it holds a CPU.
  - At most 4 abandoned statements run in the process; past that no DuckDB
    statement starts under a run until one ends.
  - The statement thread's CPU time is charged to the run, so a loop of long
    single-task statements trips the instruction budget (the 2 MB `instr` above
    now ends at 2.1 s on the default budget).
  - An abandoned statement keeps its reference on the file's shared instance, so
    reopening the file while it runs does not make a second instance.
  - Statements run outside a run (migrations) still run inline. A statement under a
    run costs about 30-60 us more.

- **A GPU build on a host with no GPU device could not load a JS app importing `hull:gpu`.**
  The runtimes registered `hull.gpu` / `hull:gpu` only when a device was found, so a
  declared `import { gpu } from "hull:gpu"` failed the app's load ("unknown hull module"),
  and in Lua `require("hull.gpu")` raised `module not found` (only a `pcall` let the app
  fall back).
  - Both runtimes now register the module whenever the binary has a GPU backend (a
    monolithic `HL_ENABLE_GPU` build or a composed `--with=gpu`;
    `hl_gpu_backend_present`). With no device, `gpu.available()` is false,
    `gpu.devices()` is empty, and every other call (including `gpu.async.*`) raises
    `gpu.<name>: no GPU device on this host`. The module gate and the optional `?`
    form are unchanged: an undeclared `hull/gpu` is still refused, and a binary with
    no backend still binds `null` for `"hull/gpu@1?"`.
  - A test build (`HL_GPU_HELPER_TEST_HOOKS=1`) takes `HULL_TEST_GPU_NO_DEVICE=1` to act
    as a host with no device; `tests/e2e_gpu_hull_test.sh` now runs its Lua and JS legs
    that way too (the JS leg was skipped without a device), plus unit tests in both
    runtimes over the mock backend.

- **`hull test`, `hull agent test` and a built `app.main` binary had no `hull/gpu`.**
  Only the server's startup opened a GPU context, so in a GPU build an app requiring
  `hull.gpu` (`hull:gpu`) failed to load under `hull test` (Lua: `module not found`,
  JS: `gpu` was `null`). A binary built with `--with=gpu` whose app has only
  `app.main` had the same gap.
  - Every entry point that runs app code now opens the context the same way
    (`hl_gpu_ctx_open`, `cap/gpu_setup.c`): backend, device and shader policy before
    the app's top level runs, then the manifest's gating, device allowlist and
    `gpu.dynamic_shaders`. The `app.main` runner opens it before its phase-1 sandbox,
    as the server does. Commands that only inspect an app open no device.
  - A built `app.main` binary now starts the shader compile helper as the server does,
    so `gpu.dynamic_shaders` checks runtime WGSL source there too.
  - `tests/e2e_feature_gpu.sh` wrapped the require in `pcall` and took the missing
    module for "no GPU device", so its device sections never ran, on any host.
    `HULL_E2E_REQUIRE_GPU=1` now fails when a GPU host skips them.
    `tests/e2e_gpu_hull_test.sh` (`make e2e-gpu-hull-test`) checks `hull test` against
    the server's view of the device. INV-12 refuses `hl_cap_gpu_init` outside `cap/`.
- **Lua `hull test` aborted on an empty-body response.** A `test.get` (or `post`,
  ...) whose response had no body - a redirect, a bare status, `res:text("")` -
  ended the whole test run with a malloc abort. The harness kept the response's
  own pointer for an empty body and freed it; the result now holds only its own
  copies. JS was not affected on its normal path. Present since at least 0.20.
- **JS `test.eq` is `===`.** It compared strings as C strings, so two strings that
  differed only after an embedded NUL were equal. Values of different types were
  compared by their raw payloads, so `test.eq(0, null)`, `test.eq(1, true)` and
  `test.eq(null, undefined)` passed, and two equal BigInts past the small-integer
  range failed. A JS test that relied on the loose comparison now fails (Lua
  `test.eq` was already raw equality).
- **`gpu.dispatch` with only `outputTexture` / `output_texture` reads that texture
  back.** The default buffer read-back (buffer 0 in JS, 1 in Lua) came first. A
  texture-only shader therefore failed with `output_buffer_index_out_of_range`
  after it ran, as the documented example did, and beside a buffer the texture
  was never read back. An explicit `output` still reads the buffer.
  `examples/gpu_texture` (both runtimes) answered 500 on `/process`: it also
  "created" its output texture with `gpu.texture(name, null)`, which destroys
  one. It now makes it from zeroed bytes and verifies on Metal. The docs now say
  a texture read-back returns raw bytes, not an HlImage.
- **Example apps the new type check found broken** (JS unless noted).
  - `examples/health_etag` and `examples/image_processing` used an `app` global that does
    not exist, so they failed at load.
  - `image_processing` and `gpu_texture` called the image `width` / `height` / `format` /
    `size` getters as methods.
  - The `hypermedia_photos` tests called `db.exec` on the module object.
  - `irc_chat` (both runtimes): federation keyed every outbound peer by a client
    connection's nonexistent `id`, so all peers shared one handshake slot. A binary
    WebSocket frame failed JSON parsing in JS where Lua accepted it.
  - `timers`, `async_http` and `multipart_upload` (both runtimes) declared manifest keys
    the runtime ignores (`database`, `name`, `version`).
- **Docs that disagreed with the JS runtime:** the auth-flows templates and secret
  option, the oauth `onLogin` example, the ratelimit default key (per client IP, not
  one global bucket), the WebSocket client / server module names, the JS `tui.poll` and
  `tui.caps()` shapes, `qrcode`'s `ecLevel`, `image.encode`'s formats, and `pagination`
  (now documented).

## [0.21.0] - 2026-11-12

New features (MariaDB `client_ed25519`, MySQL `caching_sha2_password` full authentication over the
RSA key exchange, `gpu.async.compile` / `gpu.async.load`, `conn.udf` on a `db.open` connection,
and `hull test` for CLI apps through `test.run_main` / `test.runMain`), then audit round 45 (C, JS
and Lua) over them, with every finding fixed. Most of the findings were in the new code (the
`hull test` event loop, the async GPU compile, the MySQL auth exchange). Read the upgrade notes:
two changes alter an error or output that app code or scripts may match.

### Upgrade notes

- **MySQL: a server's FULL_AUTH request is refused unless `caching_sha2_password` is the active
  plugin.** Under `mysql_native_password` or `client_ed25519` a real server never sends one, so
  only an on-path party asking for the password is affected.
- **A full worker-pool queue is a `busy` refusal.** `db.async`, `compute.async`,
  `worker.dispatch` and `gpu.async.*` raised a plain error there; the error now carries the
  `busy` code, so app code matching the old message text should test `e.code` (JS) or the
  `[hull:busy]` prefix (Lua) instead. The stdlib (jobs, outbox) now hands such work back.
- **`hull update` prints every version without a `v`** (`current  0.20.1`, `latest   0.21.0`), as
  `hull version` does; a script parsing its output may need adjusting.

### Added

- **MariaDB `client_ed25519` authentication** (`IDENTIFIED VIA ed25519`, #1062).
  The client signs the server's nonce with the Ed25519 key derived from SHA-512
  of the password, the empty password included. This works from an
  AuthSwitchRequest or from a greeting that names the plugin, on any sslmode.
  Over an unverified channel it logs the same once-per-DSN WARN as native /
  caching_sha2.
- **MySQL `caching_sha2_password` full authentication over the RSA public-key
  exchange** (#1063). Without TLS, full authentication now uses the server's RSA
  key. Pin it with `?server_public_key=<PEM file or the PEM itself>`, or opt into
  fetching it with `?get_server_public_key=true` (anyone on the path can replace
  a fetched key; Hull WARNs). Before this, an account whose hash the server had
  not cached could log in only over verified TLS. Over unverified TLS
  (`sslmode=require`, or `prefer` against a TLS server) full authentication is
  still refused, because the server expects the cleartext password on any TLS
  session. A key file named in a manifest DSN must sit inside the app directory
  (or `@state/`); a `db.open` DSN may give only the inline PEM.
- **`gpu.async.compile(name, wgsl, opts?)` and `gpu.async.load(name, opts?)`**
  (Lua and JS, #1064). They compile a WGSL shader without blocking the event
  loop: the calling run parks until the pipeline is installed (Lua returns
  `true` / `nil, err`; JS returns a Promise). They run the same charge, shader
  source policy, pre-checks and compile-helper verdict as `gpu.compile` /
  `gpu.load`, with the same errors. The compile deadline still applies
  (`compile_timeout`), and while the compile runs the device answers other GPU
  calls with `gpu_busy`.
- **`conn.udf.register` / `unregister` on a SQLite `db.open(dsn)` connection**
  (Lua and JS, #1065). A UDF registered there runs in that connection's own
  synchronous statements. As on a registry connection, `conn.async` runs on a
  worker connection that has none. `close()`, or collection of the connection,
  drops its UDFs. A UDF that refers to its own connection does not keep it
  alive, and `db.open` at the 16-connection cap collects once before refusing,
  now with the `busy` refusal code. `close()` from inside a UDF running on that
  connection is refused.
- **`hull test` runs CLI apps** (#1066). `test.run_main(args, opts)` (Lua) /
  `test.runMain(args, opts)` (JS) runs the app's `app.main` once in-process and
  returns `{ code, stdout, stderr }`, with `ctx.stdout` / `ctx.stderr` captured.
  `opts.stdin` feeds `ctx.stdin`. `opts.env` is `ctx.env`, limited to the
  manifest's `env` names. `opts.timeout_ms` / `timeoutMs` bounds main's waits
  (`hull.sleep`, `http.fetch`, `db.async`, `compute.async`), which `hull test`
  and `hull agent test` now drive on an event loop of their own. main runs on
  the test case's instruction budget, as a `test.get` request does. An app with
  routes and `app.main` gets both helpers; an app with neither fails with a
  clear message. The `hull new --type cli` / `--cli` scaffolds and
  `examples/cli_modular` ship working tests.

### Fixed

- **`test.run_main` / `test.runMain` and `test.get` accounting (audit 45).**
  The runs they start get only what the calling case has left of its
  instruction budget and deadline (each had a fresh budget and app.main's
  10-minute deadline), several runs in one loop tick all count (the earlier
  ones' counts were lost), and their time is no longer measured a second
  time around the call (a Lua CPU loop that passed in a case tripped through
  `test.run_main`). A `timeout_ms` shorter than the loop's 100 ms tick is
  honoured. A main given up on is released once its op ends (Lua kept it
  until the VM ended); in JS, work queued while main's result is read (an
  error's getter) ends with main instead of running in a later case, and an
  abandoned main's late resume is logged as such. JS `test.runMain` also
  returns `stdoutBytes` / `stderrBytes` for binary output.
- **`hull update`** escapes a release tag it refuses before printing it.
- **A `db.open` UDF's destructor** (JS) drops its function from a job rather
  than inside SQLite (audit 45, defence in depth).
- **`hull test` (audit 45).** A route handler that waits inside a `test.get`
  (`hull.sleep`, `http.fetch`, `db.async`, ...) is refused with `wait_refused`
  and answers 500, as in 0.20.1. Since `hull test` gained an event loop for
  `test.run_main`, it parked and resumed after `test.get` had freed its
  response (a crash, both runtimes). Lua `test.run_main` returned truncated
  output, and wrote into freed memory, once a stream passed 1 KiB; and a
  `test.run_main` started from a task while another was finishing reported
  the wrong status.
- **Concurrent `gpu.async.load` of one shader (audit 45).** A second
  `gpu.async.compile` / `gpu.async.load` of a shader that is still compiling
  waits for that compile and gets its result, instead of `gpu_busy` - lazily
  loaded shaders failed under concurrent requests.
- **`gpu.async.compile` / `gpu.async.load` (audit 45).** A request that goes
  away while its shader compiles no longer throws the compile away: the shader
  is still installed. A finished compile is installed by the first GPU call
  after it instead of waiting for a pool thread, so a busy pool no longer keeps
  the device `gpu_busy`, and a finisher that runs late reports the result
  instead of `compile_timeout`.
- **A full thread pool is a `busy` refusal (audit 45).** `db.async`,
  `compute.async`, `worker.dispatch` and `gpu.async.*` raised a plain error
  when the worker pool's queue was full; it now carries the `busy` refusal
  code like every other admission cap, so the stdlib (jobs, outbox) hands the
  work back instead of counting a failed attempt.
- **MySQL auth (audit 45).** A FULL_AUTH (AuthMoreData) request is refused
  unless caching_sha2_password is the active plugin: under native or
  client_ed25519, with `get_server_public_key=true`, an on-path party answered
  the scramble with FULL_AUTH and its own key and read the password. The RSA
  key's exponent is held to 17 bits (65537), as its fixed charge assumes, and
  a client_ed25519 signature is charged its measured cost (~3.4 ms), 8x the
  old charge.
- **`hull test`, `hull agent` and `hull mcp` accept a relative app
  directory.** `hull test app` (or `hull test ..`) failed an app's relative
  imports - JS `module not found: app/lib/a.js`, Lua `module not found:
  ./lib/a` - because the entry was named relative to the working directory
  and its imports resolved against that name as if it were app-relative; an
  absolute directory worked. The app context now makes a development app's
  directory and entry absolute, resolving the path as the kernel does
  (`realpath`, so `link/../app` follows the link; audit 45); one that cannot
  be made absolute is used as given. `examples/cli_modular` joins
  `make hull-test-examples`.
- **`docs/app_api_reference.md` no longer says WASM UDFs work with
  `db.async.query()`** (#1065). No connection's UDFs reach the worker pool.
- **`hull update` spells every version the same way.** It printed the
  running version without a `v` (`current  0.20.0`) and the release's with
  one (`latest   v0.20.1`, `installed v0.20.1`); every line now prints the
  bare version, as `hull version` does (a source build's `git describe`
  version included). The release-tag check's line also
  said `hull-update:` (its User-Agent) instead of `hull update:`; the
  feature / flavor / tools installs get the same prefix fix.

## [0.20.1] - 2026-11-10

Three audit 44 follow-ups, mainly a Windows fix: on Windows (no kernel sandbox there) a manifest
database path written with a backslash or a drive letter could open a SQLite file outside the app
tree or state directory. One behaviour change: `hull/ssh` refuses a `crypto` option (an
undocumented test seam) with an error naming it.

### Fixed

- **Audit 44 Lows: a TLS handshake through a caller's config with no server name, and JS
  `hull:fs` errors with no code.** `hl_tls_client_handshake_cfg` (the caller-owned TLS config
  path) now refuses a NULL or empty host before it makes a session, as the CA-bundle path has
  since audit 29: the caller's context may verify, and with no name set the handshake checked
  the certificate chain but not the name. JS `fs.read` / `write` / `stat` / `list` / `mmap`
  errors now carry an own `code` (`not_found`, `invalid_path`, ...; the message is unchanged,
  except an unnamed `fs.mmap` failure now reads `fs.mmap: mmap_failed`), and `ssh.fileStore`
  recognises a missing known_hosts file by `e.code`, no longer by matching the message text.
  (The third finding of the batch, a manifest `limits.route_concurrency` prefix sidestepped by
  another spelling of the path, was checked and not reproducible: Keel's router normalises no
  path, so only a path that starts with the prefix reaches a route under it.)

- **Windows: a manifest file DSN with a backslash or a drive could leave the app tree** (audit 44,
  A2 / A3, Medium on Windows). `databases.named` / `databases.internal` file DSNs (`@state/` ones too)
  were confined with checks that split only on `/`, so on Windows - a cosmo APE, with no kernel sandbox
  there - `data\..\..\x.db` or `@state/a\..\b.db` had no `..` component for them and opened outside
  the root, and `C:x.db`, a trailing dot or space and an 8.3 short name were read differently by the OS.
  The app-supplied part of such a DSN is now refused with the fs policy's rule, which is one predicate
  (`hl_host_path_unsafe_on_windows`) shared by the fs policy, the fs resolver and `hl_cap_fs_validate`
  (`db.open`, blob roots). New lint rule INV-11. Tests:
  `db_registry_audit44.windows_backslash_dsn_refused`, `db_dynamic_audit44.windows_backslash_refused`,
  `fs_policy_audit44.windows_rule_is_shared`.

- **`hull/ssh`: the crypto test seam is a test hook, not a public option** (audit 44, Low, both
  runtimes). `ssh.connect`, `ssh.fingerprint`, `ssh.load_key` and `ssh.file_store` (JS
  `connect`, `fingerprint`, `loadKey`, `fileStore`) took an `opts.crypto` table meant for the
  unit tests. App code could pass one, and the transport draws its randomness, key exchange,
  ciphers and host-key verification from it: the app chose every byte written to the granted
  host after the identification line and could make any host key verify. Each entry point now
  refuses a `crypto` option with an error naming it, before it dials or computes anything; the
  suites swap the crypto through `hull._test_hooks` / `hull:_test_hooks` (`set_crypto` /
  `setCrypto`). An app that passed `crypto` gets the error; drop the option.
  (`ssh_audit44.public_crypto_option_refused`, test_lua / test_js.)
- **`docs/cli_mode.md` described a JS `ctx.stdin` that does not exist.** It
  listed `readLine()` / `readAll()` returning Promises; the binding has
  `read(mode)`, synchronous, returning a string or null, and `close()`.

## [0.20.0] - 2026-11-10

Audit round 44 over v0.19.0 (C, JS and Lua), with every finding fixed: no High, 13 Medium and
about 60 Low. Five of the Mediums are in v0.19.0's `@state/` database code, and one in its
SIGINT / SIGTERM handling, so apps on v0.19.0 should take this release. Read the upgrade notes:
one change refuses a MySQL login that used to work.

### Upgrade notes

- **MySQL 8 accounts using `mysql_native_password` over unverified TLS are refused.** A MySQL 8
  server reaches a native-password account through an auth switch, and that switch now goes
  through only when the server certificate was verified (`sslmode=verify-ca` /
  `verify-full`) or under `sslmode=disable`: over `prefer` / `require` the SHA-1 response to the
  server's nonce could be cracked offline by whoever answered. Move the account to
  `caching_sha2_password`, or verify the server. MariaDB and MySQL 5.7, whose default plugin is
  native, keep working on any sslmode (with a one-time WARN when unverified).
- **PostgreSQL / MySQL: widen the stdlib's timestamp and size columns by hand.** New `_hull_*`
  tables declare them `BIGINT`; existing tables keep 32-bit `INTEGER` (2038, 2 GiB attachments)
  until you run the `ALTER TABLE` statements listed under Fixed (the data-layer entry). SQLite is
  unaffected.
- **Smaller behaviour changes:**
  - An inherited ignored SIGINT / SIGTERM stays ignored (`hull app.lua &` from a script no longer
    reacts to `kill -INT`); an app with `app.main` and routes exits 128 + the signal, without
    serving, when a signal arrived while main ran.
  - The idempotency in-flight lease is 660 s, whatever the key's TTL.
  - `jobs.cleanup` keeps the newest job and event row (a high-water mark for MySQL before 8.0).
  - Lua `http.post` / `put` / `patch` (sync and async) raise on a table body; options go third.
  - Lua `tui.input`'s `max_len` counts code points, not bytes; a health check may not be named
    `db`; `app.manifest()` is refused after the app's top level.
  - PostgreSQL replies are capped at 64 MiB per message.

### Fixed

- **WAMR app-heap allocator bounds: rated and tested** (audit 44). The round-42 question - whether
  WAMR's `ems` allocator checked a whole heap node or only its start - is closed: only the start,
  so a guest module could corrupt its own app-heap metadata and make the host allocator read or
  write a node's fields past the end of linear memory (no guard region). Rated A3 / Medium, A2 for
  a planted `.wasm` in development; fixed by WAMR patch 0009 (#1022), which landed without a test.
  New regression test `wamr_audit44.ems_node_past_heap_end_is_corruption`
  (`tests/hull/cap/test_wamr_ems.c`) faults with 0009 reverted and reports heap corruption with it.
  The Postgres raw-text session-SQL residual (a comment between keywords) is recorded as an
  accepted residual in `docs/design/audit_convergence.md` §11a. Test-only:
  `js_audit11.rsa_verify_is_charged_by_the_key` runs 100 oversized-signature verifies, not 1000,
  under its 1M budget (1000 used ~67% of it and tripped on a slow macOS runner).

- **A WebSocket the app closes itself runs its `on_close` again** (audit 44 M5, a
  regression from #1007): `conn:close()` / `conn.close()` set the node's `closed`
  flag, and the registry lookup skipped closed nodes, so when Keel delivered the
  close the runtime found no node - the app's `on_close` never ran, and the node,
  its conn object and the endpoint's count leaked (`ws.connections()` over-reported
  for good, `ws.broadcast` was over-charged). The lookup now skips only nodes whose
  `on_close` ran (their Keel pointer is cleared), so a reused address still never
  resolves to a stale node. Also: Lua's teardown invalidates every conn still
  registered before the registry is freed, so a `__gc` that `lua_close` runs reads
  the conn as closed instead of a freed node (as JS already did); and the JS
  `ws.connect` client finalizer cancels its connect / close deadline whenever the
  loop is reachable, shutting down or not (the Lua twin since audit 38). Tests:
  `ws_audit44.*` (`tests/e2e_ws_close.sh`, `make e2e-ws-close`; test_ws, test_lua),
  `js_ws_client_audit44.finalizer_disarms_while_shutting_down`.

- **app.main's interrupt handling (audit 44, `src/hull/shared/main_signal.c`).** An app with
  `app.main` AND handlers whose main handled SIGTERM / SIGINT and returned 0 fell through into
  the serve loop, so the stop request was lost and the process served until SIGKILL: a signal
  that arrived while main ran now ends the process before the server starts (exit 128 + the
  signal; main's non-zero code still wins). An inherited SIG_IGN is left ignored; removing the
  handler no longer clobbers one installed after it (the TUI's) and a handler left in that
  chain passes signals on; the self-pipe's write end stays open for the process lifetime, so a
  handler on another thread never writes to a reused descriptor; the signal counter is an
  atomic. JS: main's own code after `await ctx.signal.promise` may read `ctx.stdin` again.
  Tests: `main_signal_audit44.*`, `cli_interrupt_audit44.main_then_serve_sigterm`,
  `{js,lua}_main_signal_audit44.stdin_after_signal_await`.

- **The `@state/` default database (v0.19.0, gap 3) is now seamless for the app's top level,
  `hull migrate` and the agent** (audit 44). When `databases.named.default` replaces the
  implicit default: the old connection is closed in place, so a `db.default()` object captured
  at the top level is the new default (the registry compacted its slots, and that object then
  drove another connection, typically the internal database); an internal connection a
  top-level `session.init()` / `rbac.init()` opened is reopened on the new internal database,
  with the `_hull_*` tables it made carried over; `worker.dispatch`'s `db` follows the new
  default on the server path (it kept the removed `<app>/data.db`). `hull migrate` moves the
  stdlib's tables into `<state>/.hull/internal.db`, the file the runner reads - it used
  `<state>/data.db.hull-internal`, and a later `--no-migrate` start passed its check with an
  empty internal database (no TOTP rows: a 2FA user signed in with a password). A network /
  `"$VAR"` manifest default clears the internal database worked out from the implicit one, so
  `_hull_*` no longer stay in a per-instance local file and the `databases.internal` WARN is
  given. Tables a top-level `init()` made on the implicit default itself (`jobs`, outbox,
  inbox, the kv SQL store, search, and the `_hull_*` tables under `--keep-internal-in-app-db`)
  are carried into the new default when the implicit one was created by this run - a top-level
  `jobs.init()` app failed with "no such table" against its `@state/` default; a table that
  cannot be carried (a view, a virtual table, a default that is not SQLite) is named in a WARN. `hull agent db` / `sql` no longer create the state database and directory (the MCP
  reload no longer opens the state database at all), and `blob.init` on an `@state/` root
  checks for symbolic links from the state directory, not the app directory's length.

- **`hull/ssh` audit 44: the Lua and JS clients brought back into line, and their edges
  closed.** Lua `Sftp:send` now marks the session broken when a multi-chunk request is cut
  short between chunks (a refusal, a closed channel), as JS did, so the next request cannot
  continue a cut-off frame. Lua reads every `tunnel` option once (`rawget`, headers copied as
  strings), so a table answering differently on a later read cannot hand the dial and the
  upgrade's `Host` / path something other than what was checked. A runtime refusal raised by
  the relay stream's write (`wait_refused`, `busy`) reaches the caller unchanged instead of
  as `io_error`, and a refusal during the upgrade closes the relay stream at once. Both
  runtimes now refuse an RSA host key whose `e` or `n` is not minimally encoded (one key,
  one blob, as trust and `@revoked` compare them), a packet with an empty payload in all
  three framings, a second CHANNEL_OPEN_CONFIRMATION, and an exec `max_output` / SFTP read
  `max` that is not a non-negative integer (`bad_argument`); an `on_banner` / `onBanner`
  error is re-raised as is (and Lua closes the transport, as JS); a `connect` refused for its
  own arguments no longer spends a `pending_trust()`. JS `read` on the byte stream charges
  the most it can take before reading, so a trip no longer discards bytes already taken.
  Tests `ssh_audit44.*`, `ssh_sftp_audit44.*`, `ssh_tunnel_audit44.*`,
  `js_ssh_audit44.read_trip_consumes_nothing`.

- **stdlib data layer (audit 44).** A typed `jobs.subscribe` (`types = {...}`)
  now moves its cursor past the events it does not take when a drain's batch
  is not full (bounded by the commit-order horizon); its cursor stayed at the
  last matching event, so `jobs.cleanup` kept the whole event log and
  `jobs.metrics` lag grew without bound (M10). The idempotency in-flight lease
  is 660 s (the 10 min `http.fetch` ceiling plus a minute, as the outbox's
  claim lease) whatever the key's TTL; at 300 s a retry while the handler was
  still parked on a fetch ran it again (M11). `jobs.cleanup` never deletes the
  newest event or job row (MySQL before 8.0 resets AUTO_INCREMENT to
  `MAX(id)+1` on restart, so an emptied table reused ids below subscription
  cursors). `attachment.read_to_file` / `readToFile` checks the blob's
  SHA-256 against its id, as `read` does. `idempotency.respond` encodes once
  inside the store's guard and sends that string; an encode error marks the
  key unstored. `kv.open` at its 16-connection cap is a coded `busy` refusal.
  `retry.backoff` / `retry.run` require a finite `factor >= 1`. Search parity:
  `snippet` / `highlight` default to column 1 in JS too and may be combined in
  Lua; `search.index` takes at least one column of strings / numbers in both
  (JS no longer `String()`s values); JS `maxQueryLen` counts UTF-8 bytes. Lua
  `jobs.events` / `subscribe` copy their type lists checked (no comma, at most
  32 bytes, the list at most 255 bytes joined), and `jobs.dead` / `stats` /
  `metrics` check their `queue` scope, in both runtimes. Lua inbox treats `""`
  as the default source and stores an empty outbox idempotency key as NULL, as
  JS does; Lua `outbox.cleanup` takes `also_failed`, and both check `max_age`.
  Timestamp and size columns of the jobs, attachment, session, totp, inbox,
  outbox, idempotency, auth-flows and audit-log tables are now `BIGINT` (32-bit `INTEGER` on
  PostgreSQL / MySQL ended in 2038). **Existing PostgreSQL / MySQL deployments:
  migrate by hand** - `CREATE TABLE IF NOT EXISTS` leaves existing tables as
  they are. On PostgreSQL, `ALTER TABLE <t> ALTER COLUMN <c> TYPE BIGINT` for
  each column below; on MySQL, `ALTER TABLE <t> MODIFY <c> BIGINT` keeping the
  column's `NOT NULL` / `DEFAULT` (e.g. `ALTER TABLE _hull_jobs MODIFY run_at
  BIGINT NOT NULL DEFAULT 0, MODIFY claimed_at BIGINT, MODIFY created_at BIGINT
  NOT NULL, ...`):
  `_hull_jobs` (run_at, claimed_at, created_at, updated_at, claim_started_at),
  `_hull_cron` (next_run_at, last_run_at, updated_at), `_hull_ratelimit`
  (window_start), `_hull_workflow_steps` (created_at), `_hull_workflow_signals`
  (created_at, consumed_at), `_hull_job_events` (ts), `_hull_job_subscriptions`
  (lease_until, updated_at), `_hull_attachments` (size, uploaded_at),
  `_hull_attachment_orphans` (queued_at), `_hull_sessions` (created_at,
  last_accessed, expires_at), `_hull_totp` (created_at, updated_at),
  `_hull_totp_recovery` (used_at), `_hull_totp_pending` (created_at),
  `_hull_totp_attempts` / `_hull_totp_attempts_by_ip` (last_failed_at,
  locked_until), `_hull_totp_attempts_by_ip_user` (last_failed_at),
  `_hull_inbox_processed` (processed_at, expires_at), `_hull_outbox`
  (next_attempt_at, created_at, delivered_at), `_hull_idempotency_keys`
  (created_at, expires_at), `_hull_auth_used_tokens` (used_at, expires_at),
  `_hull_auth_pending_email_changes` (created_at, expires_at, confirmed_at),
  `_hull_auth_login_attempts` (last_failed_at, locked_until), `_hull_audit_log`
  (event_at). Tests: `jobs_audit44.*`, `idempotency_audit44.*`,
  `attachment_audit44.*`, `kv_audit44.*`, `retry_audit44.*`, `search_audit44.*`, `authflows_audit44.*`,
  `inbox_audit44.*`, `outbox_audit44.*` (test_lua and test_js).

- **GPU / compute / TUI (audit 44).** A synchronous `gpu.*` call no longer
  blocks the event loop behind `gpu.async` jobs holding the device: it waits
  in short slices that ask the run and is refused `gpu_busy` once the run's
  deadline or budget stops it (M7). `gpu.async.dispatch` refuses a shader name
  of `HL_GPU_NAME_MAX` bytes or more instead of cutting it to a prefix that
  could name another compiled shader (Lua and JS). A per-invocation WASM span
  set whose teardown fails is kept on the cache and retried at runtime
  teardown, so its mmap borrows are released (it was lost in a dead stack
  variable). The TUI input parser drops a partial UTF-8 sequence at ESC and
  re-reads a lead byte that arrives mid-sequence instead of dropping it.

- **Auth stdlib Lows from audit 44, both runtimes.** `oauth.init` refuses a `state_ttl` /
  `jwks_ttl` (`stateTtl` / `jwksTtl`) that is not a positive number of seconds (a string one
  made every JS callback "expired", a negative one expired every state); a failed JWKS fetch is
  throttled for `JWKS_MIN_REFRESH` like an unknown kid (each callback fetched again, twice in
  JS); a Lua token reply that is not JSON answers 502 instead of raising. The
  `session.login_handler` audit-metadata scrub compares keys lower-cased with `_` / `-` dropped
  (`idToken`, `accessToken`) and reaches nested tables up to 8 levels (`{ oauth = ctx }` stored
  the IdP tokens); Lua `session.load` destroys a row whose data cannot be decoded instead of
  raising. auth-flows matches the request Host to `trusted_hosts` without case (a mixed-case
  Host passed the cross-site check but its mails were dropped) and prunes its expired rows
  daily from `init` (`cleanup` / `cleanup_at`, exported as `cleanup()`), so the lockout rows of
  unknown addresses no longer accumulate. `rbac.require_role` / `require_permission` answer
  401 for a session user id they cannot key (it was a 500) and refuse a missing or malformed
  role / permission argument when the middleware is made. Lua `auth.session_middleware` /
  `jwt_middleware` take only the literal `optional = true`. Tests:
  `stdlib/{lua,js}/hull/tests/test_auth_audit44.*`.

- **Template, TUI, health and csv Lua / JS parity (audit 44, stdlib Lows).** The Lua template
  engine emitted literal template text as a long string, which Lua's lexer reads with CR, CRLF
  and LFCR folded to LF: `"A\r\nB"` rendered as `"A\nB"` while the JS twin kept the bytes. It is
  emitted as a `%q` literal now, byte for byte (`template_audit44.crlf_preserved_lua`). A Lua
  dot path with an empty segment (`a..b`, `.a`, `a.`) compiled where JS refuses it
  (`template_audit44.dot_path_empty_segment_refused`), and Lua `csv.parse` with headers kept an
  empty header as a `""` key where JS skips it (`csv_audit44.empty_header_skipped`).
  `health.register("db", fn)` overwrote the built-in DB ping's result, so a failed ping read
  `ok` in `/ready`; the name is reserved and raises in both runtimes
  (`health_audit44.custom_db_name_does_not_mask_ping`). Lua `tui.frame` sized a titled top
  edge in bytes (4 cells short with the default Unicode border) and JS in UTF-16 units; both
  count code points (`tui_audit44.frame_title_width_lua`). Lua `tui.list` gave a one-row
  title two rows (`tui_audit44.list_fit_height_lua`). JS `tui.input` edited by UTF-16 unit -
  backspace after an emoji left a lone surrogate, left / right parked between its halves, the
  password mask and cursor column counted units - and steps by code point now; `max_len` /
  `maxLen` counts code points in both runtimes (it was bytes in Lua, units in JS;
  `tui_audit44.input_surrogate_backspace_js`, `tui_audit44.input_max_len_codepoints_lua`). The
  layout and editing arithmetic moved to the internal `hull._tui_layout` /
  `hull:_tui_layout`, testable without a terminal.

- **Audit 44, tooling and runtime edges (all Low).** `--verbose` CLI logging (and the
  `-DDEBUG` line callback) printed a log record's source field - a script's module name,
  so a cloned tree's file name - raw; it is escaped like the message. `hull agent` results
  and every `hull mcp` message are written with DEL, C1 controls and stray 0x80-0x9F bytes
  escaped (`include/hull/shared/json_term_safe.h`, now shared with agent eval / inspect):
  a `data.db` value or column name reached the terminal raw. `app.manifest()` is refused
  once the app's top level has run (both runtimes): a later call from `app.main` or a
  handler installed decorations and reported a manifest the runner never extracted,
  resolved or verified. Lua `http.post` / `put` / `patch` and their `http.async` twins
  raise on a second argument that is not a string or nil (an opts table there was dropped
  silently; opts go third, as in JS). A read-only stdlib module view's `pairs` hands out
  table keys as views too. JS `compute.buffer`'s error message no longer lists WasmBuffer /
  MappedBuffer, which it does not take.

- **Audit 44, runtime / C batch.** `fs.write(path, bytes, { mode = ... })`
  through an in-root symlink (the in-place path) truncated the target before
  `fchmod`; a target the process may write but does not own failed that
  `fchmod` with the file already emptied. The mode is applied before the
  truncate, under the same lock, and a refusal leaves the content intact.
  A `db.udf` argument (and a query's TEXT / BLOB column, and a WASM UDF's
  argument) read the pointer and the length in one expression; when the
  bytes could not be made (a zeroblob expanded through the budget
  allocator) the UDF ran on an empty value or copied from NULL. A failed
  allocation is an error now, in both runtimes. Lua `tui.poll` / JS
  `tui.poll` with no event loop (`hull test`, `hull agent`) and JS
  `tui.pollSync` outside app.main waited in one blocking poll the run
  deadline could not end; they wait in 50 ms slices that ask the run. JS:
  a request object that could not be built is answered 500 without calling
  the handler (it was handed over holding exceptions); a spent multipart
  part's `read()` resolves an empty ArrayBuffer, not a string; `test.ok`
  and `test.eq` pass on a failed conversion instead of throwing their
  TypeError over the pending exception. Lua `test.eq(1, 1.0)` compares numbers by
  value and strings by their bytes, and `test.get` raises past 64 headers
  instead of dropping them. A timer that fired while its previous run was
  in flight re-added itself at shutdown (both runtimes). The macOS Seatbelt
  profile built its state directory's `.hull` deny from an uninitialised
  scratch when `realpath` failed.

- **MySQL / Postgres wire clients (audit 44).** MySQL: the server facts that
  drive SQL Hull writes - the `_hull_*` tables' binary collation, MariaDB vs
  MySQL, whether the server has roles - came from the plaintext Handshake v10
  greeting, which an on-path attacker could rewrite even under
  `sslmode=verify-full` (a PAD SPACE collation for `_hull_*` keys, no role
  restore at the session reset); every connection now reads `VERSION()` over
  the authenticated session first (`hl_my_conn_session_init`, in the same
  round trip as `SET autocommit = 1`). The auth exchange takes at most one
  AuthSwitchRequest, and **a switch to `mysql_native_password` is refused
  unless the server certificate was verified or `sslmode=disable`** - a MySQL 8
  account using `mysql_native_password` over the default `sslmode=prefer` (or
  `require`) now fails to connect with a hint: use `verify-full` / `verify-ca`,
  or move the account to `caching_sha2_password`. The greeting's own plugin
  (MariaDB's and MySQL 5.7's default native) is still answered on any sslmode;
  a password-derived response sent over an unverified channel is WARNed once
  per user@host:port. Postgres: **a frame is capped at 64 MiB** (was 256 MiB,
  `HL_PG_MAX_MSG`), refused from its header before the buffer grows - a row or
  Notice larger than that fails its query - and each received chunk is charged
  to the run as it arrives (the frame then only what is left over), as
  Valkey's replies are. New fuzzers `fuzz_pg_msg` and `fuzz_mysql_rows` drive
  the real connection layers' handlers (SCRAM, RowDescription / DataRow,
  ErrorResponse fields, column definitions, text and binary rows) over a fake
  transport; `fuzz_mysqlwire` now also reaches the column-definition,
  PREPARE_OK, version and CURRENT_ROLE()-list readers.

## [0.19.0] - 2026-11-09

### Added

- **A per-user state directory for `app.main` tools: the `@state/` root** (platform gap 3,
  PR 1 of 3; `docs/design/platform_gaps_hsctl.md` §11). `app.manifest({ state = { name =
  "hsctl" } })` (JS `state: { name }`) gives the app a second fs root: a grant or path whose
  first component is `@state` lives under `$XDG_STATE_HOME/<name>`, else `~/.local/state/<name>`
  (Windows `%LOCALAPPDATA%\<name>`; `HULL_STATE_DIR` overrides, under the same refusals as
  `HULL_CACHE_DIR`), which Hull makes 0700 and trust-checks before the sandbox applies and
  grants whole to the kernel sandbox (its `.hull` denied, like the app's). So a built CLI keeps
  its keys and state in a private directory of its own wherever it is run from, and a
  `fs.write(..., { private = true })` under it is a 0600 file in a 0700 tree - which retires
  hsctl's gap 9 once it moves there. The two roots are separate namespaces; every other `@...`
  first component is reserved; a `@state/` grant without `state.name` fails the manifest
  (`state_dir_missing`). `fs.*`, blob roots, `compute.stream` output and `tar` take `@state/`
  paths. docs/api/lua.md "Filesystem grants", docs/cli_mode.md "A per-user state directory";
  `tests/e2e_state_dir.sh` (both runtimes, sandboxed) + `test_fs_policy`.
- **The state directory holds the database too** (gap 3, PR 2 of 3). A `databases.named` /
  `databases.internal` file DSN, and `db.open`'s, may be `"@state/<file>"`, confined to the
  state directory as an app-relative one is to the app directory; and `databases.named.default
  = "@state/data.db"` names the app's DEFAULT database when no `-d` is given: the implicit
  default (`:memory:` for a built CLI, `<app_dir>/data.db` under `hull app.lua`, whose file is
  removed again) is replaced once the manifest is read, the migrations run on the named one,
  and its internal database is `<state>/.hull/internal.db`. `hull migrate` and `hull agent db`
  with no `-d` open the same file. An operator's `-d` still wins; `hull test` keeps `:memory:`.
  `hl_cap_fs_root_for` is now the one place the `@state` prefix is stripped for a consumer that
  builds an absolute path. e2e legs in `tests/e2e_state_dir.sh`; `test_db_registry`.
- **A built tool that keeps everything under `@state/` is rootless** (gap 3, PR 3 of 3 - the
  gap is closed on the Hull side). A BUILT `app.main` binary whose manifest declares `state` and
  keeps every fs grant and every file database, the default included, under `@state/` needs
  nothing from its working directory: the sandbox grants it nothing there and no longer refuses
  `/` or the home directory, so `cd ~ && hsctl status` works. Any app-relative grant or
  database, a route handler, or dev mode keeps today's rules. A built binary started from `/`
  or the home gets an in-memory implicit default database until its manifest names one, so no
  `data.db` is made there. `tests/e2e_state_dir_built.sh` (`make e2e-state-dir-built`).
- **`hull/ssh`: one transport, one host key** (platform gap 4, `docs/design/platform_gaps_hsctl.md`
  §10). `ssh.pending_trust()` (JS `pendingTrust()`) is a single-use trust: the first host key
  the server presents is the key that connection is held to (a rekey is pinned as always), a
  second `connect` with it fails `already_used`, and nothing reaches a store (`accept_host` into
  it is `not_a_store`). Every connection exposes `conn:host_key()` (`{ blob, type, algorithm,
  fingerprint }`), `conn:session_id()` (the RFC 4253 §7.2 identifier) and
  `conn:accept_host(store)` (the connection's own key into a real store), plus
  `conn:trust_pending()`; JS `hostKey()` / `sessionId()` / `acceptHost()` / `trustPending()`. An
  enrollment proof can now bind to the host key and session of the connection it travels over,
  and the app's check - after the key is known, never a handshake callback - is the trust
  decision. docs/ssh.md §3 "Pending trust"; `docs/ssh_module_design.md` §10 rewritten to what
  is built. Covered in both stdlib suites and the live-sshd phase of `tests/e2e_ssh_tunnel.sh`.
- **`app.main` observes SIGINT / SIGTERM** (platform gap 7, `docs/design/platform_gaps_hsctl.md`
  §9). Before, no handler was installed while main ran: Ctrl-C killed the process with no
  teardown and no stdout flush, so a tool could not stop what it had started. Now both runners
  install one around the main window (`src/hull/shared/main_signal.c`): the signal is delivered
  on the event loop as a run of its own - JS `ctx.signal` (`aborted`, `reason`, `onabort`,
  `promise`; AbortSignal-shaped, made in C), Lua `ctx.interrupted()` / `ctx.on_interrupt(fn)` -
  and main then has `--interrupt-grace-ms` (default 5000; `--hull-interrupt-grace-ms` in a
  built binary) to return with its own exit code; past it, or on a second signal, teardown runs
  and the exit status is 128 + the signal. A main that registered nothing is not continued:
  teardown and 128 + signal at once, with buffered stdout flushed. `tests/e2e_cli_interrupt.sh`
  (`make e2e-cli-interrupt`) covers both runtimes on both runners. docs/cli_mode.md "Interrupts".

## [0.18.4] - 2026-11-08

### Fixed

- **A plain source build (`make platform && make EMBED_PLATFORM=1`) built apps with no AEAD
  backend.** `crypto.gcm_seal` / `gcmSeal` (and `gcm_open`, `aes256ctr`, `chacha20`,
  `poly1305` - everything `hull/ssh` encrypts with) failed in every BUILT app with
  `no AEAD backend in this build (TLS is not composed)`, while `hull dev` worked. `hull build`
  links `libhull_platform.a` as an ordinary archive, and `cap/crypto_aead_mbedtls.c` exported
  nothing but its strong override of the weak `hl_crypto_aead_active_backend` that `crypto.o`
  already defines, so no undefined symbol ever named the member and the fail-closed default
  stood. Released binaries were unaffected (their base is TLS-less and whole-archives
  `libhull_feature-tls.a`). On a TLS-full base the weak default now names the mbedTLS backend,
  which pulls the TU; the `HL_TLS_FEATURE=1` sub-build defines `-DHL_TLS_FEATURE` and keeps
  the stub. Found by hsctl against v0.18.3. Design note: `docs/tls_feature.md` (Phase 1).
  Covered by `tests/e2e_build.sh` (a Lua and a JS `app.main` app built on the plain base
  round-trip `gcm_seal` / `gcm_open` and refuse a wrong tag).

## [0.18.3] - 2026-11-08

### Added (hsctl platform gaps: ssh login from env)

- **`ssh.connect.users` entries may be `"$VAR"` / `"${VAR}"` env references, like `hosts`.**
  A fleet tool whose login differs per deployment had to bake it into app source, since
  `hl_ssh_check_connect` compared each entry literally and the load-time env-ref check skipped
  `users`. The reference is read at check time through the same `hl_env_ref` parser the host
  allowlists use, the variable must be declared in `env` or `secrets`
  (`hl_manifest_check_env_refs` now covers `ssh.connect.users`), and the sealed manifest keeps
  the literal `"$VAR"`. One reference is one login: the value is accepted only as a plausible
  account name (non-empty, no whitespace, comma, `*` `?` `[` `/` `$` or control byte, at most
  255 bytes), so an environment holding `*` or `a,b` matches nothing - the no-glob rule for
  users survives. Ports stay integers. Design: `docs/design/platform_gaps_hsctl.md` §7.
  Covered by `test_ssh_policy` (`env_ref_user_*`: set / unset / `${VAR}` / `*` / `a,b` / empty /
  whitespace / over-long values, a literal containing `$`) and `test_manifest_seal`
  (`manifest_env_refs`: undeclared refused for `users` and `hosts`, declared in `env` or
  `secrets` loads).

### Added (hsctl platform gaps: JS CLI byte output)

- **JS `ctx.stdout.write` / `ctx.stderr.write` take bytes.** Every argument went through
  `JS_ToCStringLen`, so a `Uint8Array` was written as `"1,2,3"` and an `ArrayBuffer` as
  `"[object ArrayBuffer]"` - a JS CLI could not emit binary output, while Lua's writer was
  byte-safe already. Each argument now goes through the unified buffer helper the other
  byte-taking bindings use: a string (or another primitive) is written as its UTF-8 as before,
  an `ArrayBuffer`, typed array, `WasmBuffer` or `MappedBuffer` as its bytes, and a `DataView`
  or any other object is a `TypeError` (its `toString` is app code; the convention every byte
  binding follows). The per-argument charge is unchanged. Design:
  `docs/design/platform_gaps_hsctl.md` §5 (gap 6; `ctx.stdin.read(n, { bytes: true })` is
  the follow-up). Covered by `test_js.c::js_platform_gaps.ctx_stdout_write_takes_bytes`
  (0x00 0x80 0xff through a pipe, mixed arguments, the refusals).

### Fixed (built apps killed with stdout on /dev/null)

- **On Linux, an `app.main` app no longer dies (exit 134, `pledge ... for ioctl`) when its
  stdout or stdin is `/dev/null`.** glibc's first write or read on a character device probes
  `isatty()` with `ioctl(TCGETS)`. Phase 1 grants the `tty` promise that covers that only
  when a terminal is present, and `/dev/null` is a character device that is not one, so the
  seccomp filter killed the process the first time it printed under `app > /dev/null`, the
  commonest redirect in scripts and CI. Both runtimes were affected. Phase 1 now sets stdin's
  and stdout's buffering itself while still unsandboxed (glibc's own defaults: line-buffered
  on a terminal, fully buffered otherwise), so the probe never runs under the filter. Found by
  a downstream app's CI. Covered by `tests/e2e_sandbox.sh` Test 7b.

### Added (hsctl platform gaps: fs.write mode)

- **`fs.write(path, bytes, opts)` takes the file's permission bits** (`docs/design/platform_gaps_hsctl.md`
  §8, gap 2): `opts.mode` is an octal STRING of 3 or 4 digits (`"600"`, `"640"`, `"0644"`), and
  `opts.private = true` (JS `private: true`) is shorthand for `"600"`; the two may be given
  together only when they agree. Same names in both runtimes. The bits are applied exactly - the
  umask does not touch them, and a replaced file's bits are replaced, not merged. A number is
  refused with a message saying to pass an octal string (a decimal `600` is the classic mistake),
  and so is any bit outside 0666: no execute, setuid, setgid or sticky bit is reachable from app
  code, in the binding (`hl_fs_parse_mode_string`, shared by both) and again in the cap layer
  (`hl_cap_fs_write_mode`, `invalid_mode`). Without a mode nothing changes: a new file is 0644
  under the umask, a replaced file keeps its bits.
- **A private mode makes private parents.** When the mode has no group or other bit, the parent
  directories the write creates are made 0700 instead of 0755 (`HL_FS_OPEN_PRIVATE_DIRS`, a flag
  the resolver reads at its `mkdirat`); directories that already exist are never re-moded.
- **Hardening: the atomic write's temp file is now always created 0600** and `fchmod`ed to its
  final bits only after the data is written and flushed, right before the rename - before, it was
  created 0644 and carried the bytes world-readable (under the umask) until the rename, even when
  it was replacing a 0600 secret. Holds for every `fs.write`, with or without a mode, and for the
  tar extractor's writes. The in-place fallback (a write through an in-root symlink, a read-only
  directory) creates with 0600 and `fchmod`s after its truncate when a mode is given. Charging is
  unchanged. Covered by `test_fs` (`write_mode_*`, `write_temp_file_is_0600_until_the_rename`
  through the `hl_cap_fs_write_observe_for_test` seam, `parse_mode_string`) and the
  `lua_fs_write_mode.*` / `js_fs_write_mode.*` binding suites. Documented in
  `docs/app_api_reference.md` ("Filesystem writes").

### Added (hsctl platform gaps: ssh connect errno)

- **`hull/ssh` `connect_failed` now names the socket error.** A dial that failed carries
  `err.errno` (Lua) / `e.errno` (JS): the errno's symbolic name - `"ECONNREFUSED"`,
  `"EHOSTUNREACH"`, `"ENETUNREACH"`, ... (`"E<number>"` for one Hull has no name for) - so an
  app branches on a value, never on `detail`, which now ends `: EHOSTUNREACH (No route to
  host)`. The capability keeps the last attempt's errno (`HlNetStream.last_errno`, read with
  `hl_net_stream_connect_errno` beside `hl_net_stream_connect_result`; the name table is
  `src/hull/shared/errno_name.c`); a host that did not resolve, or a relay whose TLS
  handshake failed, carries none, as before. No host, port or credential is added to
  `detail`. Both runtime clients, with twin suite cases and a cap test against a closed
  loopback port (ECONNREFUSED). Design: `docs/design/platform_gaps_hsctl.md` §6.
- **The macOS Local Network hint.** When that errno is `EHOSTUNREACH` and the host the app
  dialled (the relay, with a tunnel) is an IP literal in a private or link-local range
  (10/8, 172.16/12, 192.168/16, 169.254/16, fc00::/7, fe80::/10), `detail` gains one
  sentence naming System Settings > Privacy & Security > Local Network: on macOS 15+ a
  binary not yet allowed there gets exactly this, and again after every `hull build`.
  Stdlib text, read from the literal the app wrote; a resolved address never reaches it.
  `docs/ssh.md` §10 has the row.

## [0.18.2] - 2026-11-07

### Fixed (nightly fuzz crashes, #996 / #1017)

- **A Lua node cut off at `max_depth` no longer ends before it starts (#1017).** When nesting
  reached the parser's depth limit, the innermost expression returned without consuming a token,
  and the enclosing table field took its end from the token BEFORE its start: with blank space in
  between (`{ { { ...`), its range had `stop < start`, which `hull analyze`, `hull agent inspect`
  and discovery slice source by. `finish()` now gives a node that consumed nothing an empty range
  at its own start. Found by the nightly `fuzz_lua_source`; covered by a `test_parser` case and two
  corpus seeds.
- **`fuzz_sql_kw` #996 was already fixed by #1002.** Its input reproduces at the commit it was
  found on (940c3cfc) and not after #1002 (case-sensitive dollar-quote tags in the harness, and a
  `$` closing a nested dollar quote no longer glued to the next word). The input joins the corpus
  as a regression seed.

### Process and CI

- **The reproducible build container rides out a snapshot.ubuntu.com 502/503 spell of ~15
  minutes.** Three reproducible-build jobs on one PR and a release run failed on it, and the only
  fix was waiting and `gh run rerun --failed`. The apt retry policy (`Acquire::Retries` 10, with
  noble apt's exponential backoff, plus 60 s http / https timeouts) now sits in
  `/etc/apt/apt.conf.d` before `repro-sources-list.sh` runs, so it also covers the helper's own
  `apt-get update` / `install ca-certificates`, which had no retries at all. The composite action
  retries the whole image build with exponential backoff (30 s, 60 s, 120 s, then every 240 s)
  until 15 minutes have passed, instead of three attempts over ~45 s. The package set is
  unchanged: the snapshot pins every version and apt checks the signed Release files, so a retried
  build is the same image. There is no second source for the Ubuntu snapshot archive, so a
  multi-hour outage still fails the job.

### Security (defensive hardening)

- **WAMR's app-heap corruption checks cover the whole node (WAMR patch 0009).** The allocator behind a
  module's inserted app heap keeps its bookkeeping inside guest linear memory, and its integrity checks
  tested only a node's start address before reading or writing the node. With no guard region, a
  one-page module's heap ends where the mapping does. Each check now requires the whole node (or chunk)
  inside the heap, with overflow-safe arithmetic; a failure is reported as heap corruption and the call
  fails, as before. No exploit is known; this closes a gap earlier audit rounds left open as a
  non-finding. See [docs/wamr_patches.md](docs/wamr_patches.md).

### Changed (quiet built apps on macOS)

- **`hull build` on macOS no longer prints `ld: warning: no platform load command found in
  '.../app_registry.o', assuming: macOS`.** The compiler-free object emitter now writes an
  `LC_BUILD_VERSION` load command (platform macOS, minimum 11.0 on arm64 / 10.13 on x86_64 - the
  object holds data only, and an object older than the link's deployment target never warns).
  Covered by two `test_obj_emit` cases.
- **A built app prints only its own output on start.** Hull's step notes are now DEBUG, not
  INFO / WARN: `[sandbox] phase 1 skipped` / `phase 1 pledge applied`, `[sandbox] applied (...)`,
  `[sandbox] Hardened Runtime not active` (a code-signing fact, identical on every run of every
  app `hull build` links, with Seatbelt applied either way), and `[hull:c] manifest: ...`,
  `modules resolved`, `compute not declared`, `running app.main`, `app.main exited`. The app.main
  runner of a slim-base app now logs at INFO (it printed every level, app `log.debug` included),
  like the server. Lines reporting a real loss of protection stay WARN: `NO kernel sandbox on this
  host`, every `DEGRADED` line, failed unveils. See them with `-l debug` (server) or
  `hull --verbose app.lua`. No sandbox behaviour changes.

## [0.18.1] - 2026-11-06

Full PR list:
[GitHub release v0.18.1](https://github.com/artalis-io/hull/releases/tag/v0.18.1).

### Added

- **`hull/ssh` for JavaScript.** `import { ssh } from "hull:ssh"` is the JS twin of the Lua SSH
  client: exec, SFTP, WebSocket-relay tunnels and host-key trust stores. It sits over the same
  capability layer (`hl_cap_ssh_open`, the net stream), so `manifest.ssh` grants, the dial clamp,
  the 32-stream cap (`too_many_streams`), host-key verification and every error code are the same.
  The protocol stack is a line-for-line port with twin suites, and `e2e_ssh_parity` /
  `e2e_ssh_tunnel` / `e2e_ssh_key_passphrase` now run every scenario on both runtimes.
  - The JS API is idiomatic: Promises, camelCase options, failures rejected as Errors carrying
    `.code`, byte strings for bytes (buffers accepted as input), and 0-based `authKey` / `e.key`.
  - `hull:crypto` gains the primitives the protocol composes: `gcmSeal` / `gcmOpen`,
    `aes256ctr`, `chacha20`, `poly1305`, `bcryptPbkdf` / `bcryptPbkdfEnv`, and
    `BCRYPT_MAX_ROUNDS`, matching Lua.
  - `examples/ssh_fleet/app.js` is the JS twin of the Lua example. The parity table is in
    [docs/app_api_reference.md](docs/app_api_reference.md#ssh-client-hullssh).
  - Lua change: a runtime refusal (`[hull:wait_refused]`, e.g. an exec inside a transaction) is
    now raised unchanged by `hull.ssh`. It used to be returned as `io_error`.
  - Hardened before merge (JS-only, from a review of the port): a packet's send and read each
    hold the connection for their whole duration, and the sequence number is spent before any
    await - a second task resuming between a write and its bookkeeping sealed under the number
    just used (the chacha20-poly1305 nonce), and a read that threw dropped bytes already buffered.
    `tunnel.headers` entries must be primitive strings and the tunnel options are read once, so
    a `new String(...)` header can no longer smuggle CR LF (and a second destination header) past
    the checks, nor a getter hand the grant check one relay name and the `Host` header another.
    The connection's own `busy` failure is marked as hull:ssh's (`hull:_refusal` no longer takes
    it for a runtime refusal, which `hull:jobs` handed back uncounted, re-running the command),
    and an SFTP request cut short mid-frame leaves the session broken.
  - Also from that review: peer text the JS client hands the app (a banner, an exit-signal
    message, names in error details) is decoded text, so a kept non-ASCII character no longer
    reaches a log as C1 controls; an SFTP size past 2^53 - 1 reads as `null` instead of failing
    the whole call; `maxOutput` must be a non-negative integer (`0` is a 0-byte cap, as in Lua);
    `mod_ssh.c`'s integer checks no longer cast an out-of-range double (undefined behaviour).
  - Both runtimes: the WebSocket upgrade through a tunnel runs under the connect deadline (a relay
    that never answered it parked the caller with no bound), and an operation's deadline nests
    inside another's - an SFTP call or a second exec from an exec's output callback cleared the
    outer command's `timeout_ms`, and now puts back what is left of it. `hull/ssh` admits
    `hull/time` for the clock.

### Fixed

- **TOTP recovery codes use a salted fast hash; enrolment no longer costs a large share of the run
  budget (audit-lua M1).** `totp.enroll` hashed each of its 10 default recovery codes with
  `crypto.hash_password` (PBKDF2-100k): 16M units of explicit charge plus the measured time, ~59M
  units (~60% of a default 100M-unit run) on an idle host, so enrol + confirm + verify in one request
  tripped `instruction limit exceeded` on a loaded one (a 500 in production; four unit tests failed
  under parallel load). Recovery codes are random, not passwords a person chose, so a slow KDF buys
  nothing: new codes are 16 characters (`ABCD-EFGH-JKMN-PQRS`, ~77 bits of min-entropy, up from 12
  characters / ~59 bits) and are stored as `rch1$<16-byte salt hex>$<HMAC-SHA256(salt, code) hex>`,
  verified in constant time (`hmac_sha256_verify` / `hmacSha256Verify`). Enrolment now costs ~5.8M
  units (~6% of the budget) in both runtimes. Lua (`totp.lua`) and JS (`totp.js`) write and read the
  same format. **Backward compatible:** a stored `pbkdf2:` hash (a 12-character code minted before
  this change) still verifies through `verify_password` and is consumed once, exactly as before;
  each format is tried only for codes of its own length, so a new code never pays a PBKDF2 against
  a legacy row. Existing enrolments keep working; re-enrolling mints new-format codes. The two
  `totp_rekey_batch_helper` tests run at the default budget again.

### Behaviour changes (stdlib audit 44 Lows, both runtimes)

- **Options that were silently misread now raise.** `ratelimit.middleware` refuses a `limit`
  that is not a finite number >= 1 and a `window` that is not a finite number > 0 when it is
  created (a NaN window blocked a key for good, a 0 one never limited). `validate.check` raises
  `validate: unknown type ...` for a `type` outside string / number / integer / boolean (a typo
  passed every value). `rbac.define_role` / `defineRole` takes one permission name as a bare
  string and raises on any other non-array (JS granted the string's characters as
  permissions). `search.query`'s snippet / highlight `column` (0..32767) and `tokens` (1..64)
  must be integers. `retry.run` refuses a negative or non-finite `base_ms` / `cap_ms`
  (`baseMs` / `capMs`) before calling `fn`, and caps `max_attempts` at 1000 (`math.huge` /
  `Infinity` looped for ever).
- **jobs option checks.** A `queue` (enqueue, cron, claim / work / run_worker, pause, resume,
  purge, cleanup) must be a string of at most 255 bytes (`nil` / `""` is `"default"`): a
  number was bound raw and on MySQL `5` matched `'05'`. A job `type` and `trace` are capped at
  255 bytes. `run_worker`'s `poll_ms` (`pollMs`) and `await`'s `interval` are finite
  milliseconds raised to at least 10 (0 / NaN made the idle loop spin inside one run), `await`'s
  `timeout` is finite, and `concurrency` / `max_empty_polls` (`maxEmptyPolls`) are counts.
  `init`'s `history` must be `true`, `false` or `{ queues = {...} }`, and `history_retention`
  (`historyRetention`) a finite number of seconds >= 0 (a NaN deleted every attempt row).
- **A cron schedule whose enqueue cannot succeed is parked.** A stored row an older Hull wrote
  (an empty type, `max_attempts` 0, a non-string queue) failed its enqueue on every tick, on
  every worker, with the error discarded. It is now parked as an invalid spec is:
  `next_run_at` set to the disabled marker, `last_error` naming why, a `cron_disabled` event.
  `jobs.cron` re-enables it. A failure inside the enqueue's transaction (a dropped connection)
  is still retried by the next tick.
- **ratelimit's 429 carries `Retry-After`** (the whole seconds until the window resets, at
  least 1); clients and proxies honour the header, not the body's `retry_after`.
- **JS audit-log metadata is capped in UTF-8 bytes**, as the Lua sibling's is: the 4096 cap
  counted UTF-16 units, so up to ~12 KiB of non-ASCII JSON was stored; it is also made storable
  (`_text.storable`) like every other stored app text.

### Fixes (stdlib audit 44 Lows)

- **auth-flows checks a password-reset token before the pwned-password lookup.** The HIBP check
  (an outbound fetch) ran before any token validation, so a POST with a garbage token bought one
  fetch. The token is now parsed and checked for reuse without being consumed, then the
  password is checked, then the token is consumed.
- **`session.update` takes only a session id** (64 lowercase hex), as `destroy` does since
  audit 39: a raw cookie value with a `%00` failed the UPDATE on Postgres.
- **Lookup tables have no prototype (JS):** idempotency's method gate (`Object.create(null)`)
  and the kv SQL store's backend gate (a `Set`); a method or backend named `constructor` passed.
- **`_text.storable`'s ellipsis fits inside `max`** in both runtimes (it was `max + 3`): a cut
  text is cut at `max - 3` and the ellipsis appended.
- **Lua jobs keeps a payload of `false`** (it reached the handler as `nil`; JS kept it), and
  stores an enqueue, cron or signal payload holding a NUL or bytes that are not UTF-8 as results
  are stored (`b64:` + base64 of the JSON), so Postgres / MySQL accept it. JS reads that form.

### Fixed

Lows from the post-v0.18.0 C audit:

- **JS top level (L4):** a JS app's module top level can no longer start an async op
  (`db.async`, `compute.async`, `worker.dispatch`, `http.fetch`, `hull.sleep`, ...): it is refused
  with `wait_refused`, as Lua's top level already was, and so is the code after a top-level
  `await`. A top level that did this started the worker pool before the phase-2 sandbox. As a
  second line the runners hold the worker pool until phase 2 is applied. **Upgrade note:** move
  startup async work into `app.main`. The CA anchor is now published as one record behind one
  atomic pointer, and the WASM watchdog restarts its thread for a watch armed while it was being
  stopped.
- **`--vm-thread` (L1, L2, L3):** a run whose budget or deadline is spent no longer parks on an
  op (both runtimes), so an abandoned run cannot park after standby answered 503. Standby sends
  the early 503 and starts accepting before it logs, never takes the log lock or blocks on a full
  stderr, and `die()` exits the same way. Standby's per-connection I/O is non-blocking with short
  waits, and a batch is bounded by wall time with the ceiling checked inside it.
- **SQLite busy wait (L5):** the run deadline is consulted only inside a run, so Hull's own SQL
  after a run (the teardown checkpoint, agent connections) is no longer cut short by a stale one.
- **SQLite UDFs (L15):** a UDF can no longer begin / commit / roll back a transaction, or run a
  script, on the connection that is running it (`HL_DB_ERR_REENTERED`).
- **Internal-database move (L14):** an allocation failure while the column list is read fails
  the move instead of copying a table with fewer columns.
- **GPU compile helper (L6, L7, L16):** verdicts for runtime source are no longer written to the
  sealed `gpu-shaders` disk cache (one file per distinct source, possibly request text); the
  supervisor answers before it reaps a worker that is slow to die, so the reply no longer misses
  the server's deadline and drops the helper; a stopped supervisor is reaped at the next check
  instead of staying a zombie; on macOS a clean verdict from a worker whose footprint passed its
  memory cap is reported as a memory refusal.
- **Manifest and input caps (L10, L13):** JS `perIpConcurrency` / `perIpConnections` are compared
  with the ceiling before any integer cast (a huge whole number is clamped); Lua `json.decode`'s
  per-call `max_depth` / `max_keys` are clamped to the ceilings; a JS `worker.dispatch` VM uses
  the app's input ceilings instead of the defaults.
- **Lua binding meter (L18):** a binding nested deeper than the meter depth is charged a fixed
  floor instead of running uncharged.
- **Dev tooling (L11):** the `last_error.json` MAC is computed over a buffer sized from the
  message.
- Hygiene (I1-I8): comments, `const`, an overflow guard, seal-phase aliases cleared on failure,
  `sandbox_free_error`.

### Fixed (multipart size refusals, #1014)

- **A `part.read()` refused for size skips that part, not the rest of the upload (both
  runtimes).** In JS the refusal (`multipart: part is larger than the heap limit`, and the
  "together" variant) errored the whole stream, so every later step threw `multipart: parser
  error` and the handler had to answer with the rest of the body still in flight. Keel drains at
  most 64 KiB / 500 ms after an early answer, so the close reset the connection and the client
  often never saw the 413 (a few requests in 100 under load). Now only the part is refused: the
  iterator skips the rest of it and later parts read normally, so a handler that keeps iterating
  and answers after the loop always gets its answer through. In Lua the stream already survived
  (`out of memory reading a part`), but the partial accumulator, up to the whole VM heap, was
  kept until `__gc`; it is freed at the refusal.
  - **Behaviour change:** a second `read()` or a `chunks()` of a refused part now raises
    (`... read() was refused for size; the iterator skips the rest of it`). It used to return
    the part's remaining bytes as if they were the whole part (JS), or carry on from the bytes
    already read (Lua).
  - Route caps (`maxPartSize` / `max_part_size`, `maxTotalSize`, `maxParts`, ...) are parser
    errors and still end the stream; past the bounded drain that can still reset the connection,
    by design. Covered by the new size-refusal scenario of `e2e_multipart` (both runtimes).

## [0.18.0] - 2026-11-03

Full PR list:
[GitHub release v0.18.0](https://github.com/artalis-io/hull/releases/tag/v0.18.0).

This release carries security audit rounds 18-43 and the audit-convergence campaign
([docs/design/audit_convergence.md](docs/design/audit_convergence.md)). Instead of fixing each
finding call by call, five recurring classes of finding were removed or bounded structurally:
- **Uncharged work:** every binding call is charged its measured time, and every request has a
  deadline.
- **Remote cost:** request and connection concurrency caps, plus input caps.
- **MySQL / Postgres session state:** session-altering SQL is refused, and connections are reset
  at entry boundaries.
- **Planted database files:** Hull's internal tables move to a database file Hull owns.
- **GPU compile time:** a built binary compiles only its embedded shaders.

Each phase was followed by a confirming audit.

**What the guarantees cover.** "Closed" means each phase met its agreed exit criterion, not
that the class is proven absent. In particular:
- **Engine super-linearity (QuickJS / Lua builtins):** held in the default mode by work charging,
  the engine patches, input caps and a CI complexity job. It is not bounded structurally.
- **`--vm-thread`:** opt-in. It gives a per-request 503 at the deadline, but the whole server
  stands by until the stuck call returns.

The residual risks are listed precisely in §11a of the design doc.

**Not resolved.** One question raised in round 42 has neither severity nor verdict: whether a
WAMR heap bounds check covers a whole heap node or only its start. Every automated attempt to
analyse it was stopped, and no patch for it is in this release.

Many calls that used to pass silently now refuse, are charged to the instruction budget, or
answer differently. Read the upgrade notes, then the sections below.

### Upgrade notes

- **Internal tables move out of the app database (automatic, one-time).**
  - **What moves:** sessions, roles, TOTP secrets, the audit log, idempotency keys and auth-flows
    state, unless the manifest declares `databases.internal`.
  - **Where they go:** a SQLite file Hull owns. That is `<app>/.hull/internal.db` for the default
    `data.db`, or `<database>.hull-internal` beside a `-d` database elsewhere (the generated
    Dockerfile's `/data/data.db` gets `/data/data.db.hull-internal`).
  - **How the move runs:** on the first start, Hull copies the tables one transaction per table
    and drops them only after every copy committed. An interrupted start finishes the move next
    time.
  - **`--no-migrate` deployments:** `hull migrate` performs the move too (it reads the manifest,
    so a declared `databases.internal` moves nothing; `hull migrate --keep-internal-in-app-db`
    moves the tables back). A start with `--no-migrate` skips the move, and refuses to start
    while the app database still holds tables that were not moved, naming `hull migrate`. So
    "run `hull migrate`, then start with `--no-migrate`" works unchanged, and a start that skipped
    `hull migrate` stops instead of running without its sessions, roles and TOTP enrolments.
    Before this check, such a start read an empty internal file. Sessions and roles then failed
    closed, but an empty TOTP table reads as "not enrolled", so a password alone signed in a
    user who had 2FA.
  - **Deployments:** persist and back up the internal file together with `data.db`. Deleting
    `data.db` no longer resets sessions and roles.
  - **Rollback, this release only:** `--keep-internal-in-app-db` (`--hull-keep-internal-in-app-db`
    in a built binary) keeps the old layout and moves already-moved tables back.
  - **What stays in the app database:** outbox, inbox, jobs, attachment metadata, search, the kv
    SQL store and `_hull_migrations`.
- **Connection limits and deadlines are on by default.**
  - **Per client key:** at most half of `--max-connections` open connections
    (`--max-connections-per-ip`, `limits.per_ip_connections`), and at most half of it in requests
    in flight (`--max-requests-per-ip`, `limits.per_ip_concurrency`; 429 over the cap).
  - **Deadlines:** a request head must arrive within 10 s (`--header-timeout`), and an idle
    keep-alive connection closes after 5 s (`--keepalive-timeout`).
  - **Behind a reverse proxy:** list the proxy in `limits.trusted_proxies`, or every user shares
    one key.
  - **Not a fairness guarantee:** the cap stops one client key from monopolising the server, but
    two keys can still take every connection.
- **Request handlers have a 10 s deadline (was 60 s).**
  - **What is stopped:** a handler, a middleware, or one resume of either that holds the event
    loop longer is stopped and answered `503`.
  - **Callbacks:** timers and WebSocket / SSE callbacks get 5 s.
  - **How to set it:** `limits.request_ms` / `callback_ms`, or `--max-run-ms` for every kind.
  - **Blocking calls:** synchronous `http.*` and `compute.*` calls, the SQLite lock wait and a WASM
    module's first load now end at that deadline.
  - **Charging:** every binding call is charged its measured time, so a CLI `app.main` doing long
    synchronous compute can trip its budget where it did not before.
- **`req.remote_addr` on a dual-stack listener (`-b ::`)** now reads as the client's IPv4
  address (`127.0.0.1`), not the IPv4-mapped form (`::ffff:7f00:1`). Apps that store, compare or
  key on it see a different string for the same client. IPv4-only and IPv6 listeners are
  unchanged.
- **MySQL / MariaDB / Postgres: session-altering app SQL is refused** before it is sent.
  - **Refused:** `SET autocommit`, `LOCK TABLES`, `XA`, `GET_LOCK`, `SET ROLE`, session advisory
    locks, `LISTEN`, and similar.
  - **Reset:** every connection an entry used is reset at the entry boundary. Do not rely on
    session state across requests.
- **A built binary compiles only its embedded GPU shaders.**
  - **Migration:** move inline WGSL to `shaders/<name>.wgsl` and call `gpu.load(name)`.
  - **Runtime source:** set `gpu.dynamic_shaders = true` when source really is generated at run
    time. It is then checked in a bounded helper process first.
- **Input caps.** JSON documents nested deeper than 128 levels or with objects over 100000 keys
  are refused. In JS, a RegExp source over 64 KiB and a `normalize` / `localeCompare` operand over
  1 MiB throw. Raise them with the `limits` keys.

### Fixed (audit convergence §6.4: dual-stack proxies, accept refusals)

- **A dual-stack listener recognises an IPv4 trusted proxy.** On `-b ::` an IPv4 peer arrives
  IPv4-mapped, which Keel formats `::ffff:7f00:1`. The request limiter matched that raw string
  against `limits.trusted_proxies`, and the host matcher neither equates it with `127.0.0.1` nor
  matches a CIDR such as `10.0.0.0/8` across address families, so every request through the proxy
  was keyed to the proxy's address: one client behind it with `per_ip_concurrency` requests in
  flight got every other proxied client a 429. The connection limiter's own strip looked for the
  dotted form and missed it too, counting a trusted proxy's connections. Both now go through one
  helper, `hl_conn_peer_ip` (`src/hull/cap/conn_limit.c`), which maps any IPv4-mapped spelling to
  the IPv4 address before matching. `req.remote_addr` gets the same normalisation, so on `-b ::`
  an IPv4 client is `127.0.0.1`, not `::ffff:7f00:1` - which the stdlib's per-client keys
  (rate limits, lockouts, audit-log prefixes) read as one IPv6 /64 shared by every IPv4 client.
- **Accept refusals are bounded per call.** The connection cap's accept refused and accepted the
  next connection until the backlog was empty; a refused connection takes no pool credit, so
  connections arriving faster than they were refused kept the event loop inside one accept
  callback. After 64 refusals (`HL_CONN_ACCEPT_REFUSE_MAX`) the accept reports would-block; Keel
  re-arms the level-triggered listen socket and takes the rest on a later tick.

### Behaviour changes (audit convergence §6.4: connections)

- **One client can no longer hold every connection.** The request limiter counted only requests
  whose headers had arrived, and Keel's `max_connections` is global, so a client that opened that
  many connections - each idle after one request, or each sending its headers a byte at a time
  inside the read timeout - refused every other client (confirming audit M1). The server's
  sockets now go through a socket provider decorating Keel's built-in one (`serve.c`,
  `hl_serve_conn_*`, over `src/hull/cap/conn_limit.c`), which counts open connections per client
  from accept to close - idle keep-alive connections, connections still sending headers and
  upgraded WebSockets included - and closes a connection over the cap as soon as it is accepted
  (a best-effort `429` first on a plain-HTTP listener). The key is the request limiter's (IPv4,
  IPv4-mapped as IPv4, IPv6 by /64) taken from the TCP peer; peers in `limits.trusted_proxies`
  are not counted. Default: half of `--max-connections` (128 at 256); manifest
  `limits.per_ip_connections` (JS `perIpConnections`), operator flag `--max-connections-per-ip N`
  (`--hull-max-connections-per-ip` in a built binary), `0` = off.
- **Request heads and idle keep-alive connections have deadlines.** A connection must deliver a
  complete request head within 10 s of its first byte (of its accept, for its first request - a
  TLS handshake included); Keel's read timeout restarts on every byte, so it never stopped a
  client dripping its headers. A keep-alive connection that sends nothing for 5 s after a
  response is closed (it was held for the 30 s read timeout). Flags `--header-timeout MS` /
  `--keepalive-timeout MS` (`0` = none). A request being handled, and a WebSocket, are under
  neither deadline.

### Behaviour changes (audit convergence phase 2)

- **An HTTP handler run now has a 10 s deadline by default (was 60 s).** A request handler,
  a middleware or an SSE endpoint's handler - and each resume of one after it parked on
  `http.fetch` / `db.async` / `hull.sleep` - is stopped after 10 s holding the event loop
  (`HL_RUN_HTTP_DEFAULT_MS`), and the request is answered `503 Service Unavailable: the request
  exceeded its time limit` (it was a bare 500). Timers and WebSocket / SSE callbacks get 5 s
  (`HL_RUN_CALLBACK_DEFAULT_MS`); app.main keeps 10 min and everything else 60 s. An app sets its
  own with manifest `limits = { request_ms = N, callback_ms = N }` (JS `limits: { requestMs,
  callbackMs }`); `--max-run-ms` / `HULL_MAX_RUN_MS` still override every kind. Time spent parked
  is not counted: the deadline bounds each uninterrupted run. Per-route deadlines are a follow-up.
- **Every binding call is charged its measured wall time** (§6.1). Each app-facing binding in both
  runtimes - including `worker.dispatch` VMs and app.main - now goes through one dispatcher that
  charges the run `max(0, wall time x 64 units/us - 2 x what the call charged itself)` (a calibrated
  floor is not second-guessed by a slower or loaded machine), so a binding whose floor is missing or
  too small can no longer run free: the worst case is one call before the trip. A run under the
  default 100M budget can therefore spend about 1.5 s inside bindings; CPU-heavy runs (many password
  hashes in one request) may need `--max-instructions` raised. Waits on a peer or a user (database /
  Valkey sockets, synchronous HTTP, SMTP, the terminal, stdin), GPU device waits and `fsync` are
  excluded (WASM guest code is charged: see the §6.2 entry below). Time off the CPU (preemption on a loaded host) is not charged as work: a
  slow call is charged at most the run's CPU time so far, and switches the VM to reading the
  thread's CPU clock for the next 100 ms, during which a call costs its CPU time plus at most 32 us
  off the CPU. A trip that lands while a binding raises its own error is re-raised by `pcall` as the
  limit, not as that error. Lua HULL PATCH 0007 (a throw hook) and QuickJS HULL PATCH 0011 (embedder
  call hooks) carry it; overhead is ~22 ns per Lua call and within noise of a QuickJS call. Lua
  modules register through `hl_lua_setfuncs` / `hl_lua_newlib` / `hl_lua_pushcfunction`; see
  docs/design/audit_convergence_dispatcher.md.
  QuickJS's own functions are never measured: `JS_NewCFunction3` left the hook bit as `js_malloc`
  returned it, so a builtin made on reused memory was hooked at random. An uncatchable trip raised
  from C (a binding, the hooks) now makes the next step poll, as QuickJS's own interrupt does, so a
  builtin that turns it into a rejection (`Promise.race`, `Promise.all`, `new Promise`) cannot let
  the run end normally. The error report of a tripped JS run (app.main, a failed load) names the
  trip from C instead of calling the error's `toString`, which that next-step poll interrupted
  again: it printed "(an error that cannot be shown)" instead of the instruction limit.
- **A synchronous `http.get` / `http.request` and a synchronous `compute.call` /
  `instance:call` / `compute.instance()` now end by the calling run's deadline** (audit
  convergence §6.2; phase-2 confirming audit M1 / M2). Each blocks its run inside one binding
  call, where the run watchdog's flag is never seen, so it ran to its own timeout: a handler with
  `limits.request_ms = 1500` calling `http.get` on an upstream that answered after 8 s was
  answered after 8.1 s, a quadratic guest after 7.6 s, and a `/ping` sent meanwhile waited as
  long. The request's timeout (and so every redirect hop's) and the guest call's `timeout_ms` are
  now clamped to what is left of the run (`hl_run_deadline_left_ms`, recorded per thread by the
  run watch's arm / restore), and a call made after the deadline has passed is refused as a
  timeout without sending or running anything. `compute.stream` chunks and WASM `db.udf` calls go
  through the same clamp. Guest time is no longer excluded from the binding dispatcher's measured
  time: WAMR meters no AOT code, so under a production `hull build` a guest call cost the run
  nothing; it is now charged at the standard rate (64 units/us), so about 1.5 s of synchronous
  guest code in one run trips the default 100M budget. Move long guests to `compute.async`
  (a pool thread: neither clamped nor charged, it holds no loop) or raise `--max-instructions`.
  `http.fetch` is unchanged: its run parks, and the resume is a new run.
- **A SQLite busy wait and a WASM module's load now end by the run's deadline; a partial
  `json.decode` options table keeps the other ceiling** (audit convergence §6.2; phase-2
  confirming audit L1 / L2 / L3).
  - *L1.* SQLite's own `busy_timeout` handler slept the event loop without asking the run's budget
    or deadline: under `request_ms = 1500`, a write behind a `db.async` bulk INSERT answered 503
    after ~4.9 s and a concurrent request waited ~4.6 s, none of it charged. Hull connections now
    use their own busy handler (`db_busy`, `cap/db.c`): it keeps the connection's busy_timeout
    (5000 ms, at most `HL_DB_MAX_BUSY_TIMEOUT_MS`) as its total, sleeps in 10 ms slices excluded
    from the binding meter, asks the bound budget with a 0-unit charge before each slice and stops
    at the calling thread's run deadline (`hl_run_deadline_left_ms`); a db.async op (no run
    deadline on a pool thread) waits under its own op budget. An app `PRAGMA busy_timeout = N`
    (still capped at 5000) now sets that handler's total instead of installing SQLite's sleeping
    one: the pragma is applied by Hull and skipped (no error, no row), so a bare
    `PRAGMA busy_timeout` reads 0 on a Hull connection.
  - *L2.* Modules load lazily at the first `compute.call`, and the load-time probe (start / ctor
    functions, `hull_version`) ran under the 10 s default whatever was left of the run. It is now
    clamped to the run's deadline; a load with no time left, or stopped by the run's deadline, is
    reported as `timeout` (`HL_WASM_ERR_TIMEOUT`) and not cached, rather than refusing the module.
  - *L3.* `hull.json.decode(s, { max_depth = 10 })` dropped the configured key ceiling entirely
    (and `{ max_keys = N }` the depth one). The options are now merged over the configured
    limits: only the fields given override. The JS `hull:json` decode takes no options (its
    ceilings are runtime-wide, `JS_SetInputLimits`), so it had no such gap.

### Process and CI

- **Invariant lint (`make check-invariants`).** Phase 1 of the audit-convergence design
  (docs/design/audit_convergence.md): CLAUDE.md's "a new X must Y" rules become checks over the
  C sources, run by a new `invariants` CI job and by `make lint`. INV-1..INV-10 cover budget
  charging in bindings, raw `sqlite3_*` outside the cap layer, JS waits inside a transaction,
  JS entry ends, disk loaders in built binaries, raw terminal writes, uncharged `JS_RunGC`,
  SQLite opens registered before they are read, Lua resumes without the resumer, and
  undocumented vendored-engine changes. Today's justified exceptions are listed with reasons in
  `scripts/invariants_allowlist.txt`, and a stale entry fails the lint, so the list only
  shrinks; `make check-invariants-selftest` proves each rule fails on a bad fixture.
  docs/invariants/README.md describes how each rule decides.
- **Nightly fuzzing with a kept corpus.** `.github/workflows/fuzz-nightly.yml` runs every
  libFuzzer target for 30 minutes a night from the committed seeds plus the corpus grown on
  earlier nights (cached, minimized), uploads any crashing input and opens an issue for it.
- **Audit process.** docs/audit_process.md: the A1 / A2 / A3 severity rubric, a regression
  test per finding that fails on the pre-fix code (checked for "audit" PRs by a non-blocking
  `audit-regression` job, `scripts/check_regression_test.sh`), an independent review pass, a
  cap on fix batches, solo engine / protocol patches, a feature freeze per round and the
  converged-area review cadence. A PR template carries the checklist.
- **Audit 43 ratchets.** The regression gate (`scripts/check_regression_test.sh`) no longer
  counts "does not build on the pre-fix code" as proof, since any test of a fix's new API does
  that: it retries with the PR's headers kept and its `tests/regression_stubs/*.c` (pre-fix
  stand-ins for new functions) linked in, and needs a case to fail at runtime; a fix that is
  nothing but new API opts out with a logged `REGRESSION-GATE: build-only <reason>` trailer.
  INV-10 now covers `vendor/pledge`, `vendor/stb`, `vendor/sqlite` and `vendor/mbedtls` too
  (numbered markers, a `docs/<engine>_patches.md` per patched engine, Hull-owned files and
  version upgrades exempt from the diff check), and checks that `vendor/wamr` is at the commit
  docs/wamr_patches.md pins; it found an unmarked audit 42 hunk in pledge's `unveil_final`,
  now marked. The self-test covers both. `fuzz-nightly.yml` pins `actions/cache` to a commit.
  A `hull test` leg checks that `.hull` stays reserved with no fs grant on the app_context.c
  path (audit 42 had a test for the serve path only).

### Changed

- **A built binary compiles only the GPU shaders it was built with** (audit convergence
  phase 3, §7.3). Every audit round found a WGSL shape the compile-cost pre-checks missed, so
  compile time of a black-box shader compiler is no longer the security boundary. In a built
  binary (serve or `app.main`), `gpu.load(name)` compiles the embedded `shaders/<name>.wgsl`,
  and `gpu.compile(name, src)` is refused with `dynamic_shader_refused` (Lua `nil, err`; JS
  throws) unless `src` is byte-identical to an embedded `shaders/*.wgsl`. The manifest opt-in
  `gpu = { dynamic_shaders = true }` (JS `gpu: { dynamicShaders: true }`) allows runtime source,
  which is compiled first in a bounded helper process (next entry). Development (`hull app.lua`, `hull dev`) is unchanged: `shaders/` on disk counts
  as embedded and inline source still compiles, with one WARN that the built binary will refuse
  it. `hull build` now checks every shader it embeds - the size cap and the WGSL pre-check, plus
  a test compile when the building hull has a GPU backend and an adapter - and fails the build
  on one that does not pass.

  **Migration:** move each inline shader to `shaders/<name>.wgsl` and replace
  `gpu.compile(name, SRC)` with `gpu.load(name)`; or, when the source really is generated at run
  time, set `gpu.dynamic_shaders = true`. The examples (`gpu_search`, `gpu_pipeline`,
  `compute_gpu_chain`) now load their shaders from `shaders/`.
- **Request concurrency and input caps are on by default** (audit convergence §6.4). A client
  address (IPv4, or an IPv6 /64) may have at most **half the server's connection limit in flight**
  (128 at the default `--max-connections 256`, so one client cannot take every slot while a
  browser, an SPA, a shared NAT address or a single-host load test is left alone); the next one gets
  `429 Too Many Requests` with `Retry-After: 1` before its body is read or any script runs, while
  other clients are served. Set it with the manifest's `limits.per_ip_concurrency` (JS
  `perIpConcurrency`; `0` = off) or the operator flag `--max-requests-per-ip N` (reserved as
  `--hull-max-requests-per-ip` in a built binary). `limits.route_concurrency` caps a route
  pattern for all clients together (`503` + `Retry-After`). **Behind a reverse proxy every request
  shares the proxy's address:** list the proxy in `limits.trusted_proxies` (addresses / CIDRs) to
  key on the last `X-Forwarded-For` entry - the stdlib's `client_ip(req, true)` rule - or raise
  the cap. Every JSON decode in an app VM (Lua `hull.json`, JS `JSON.parse` / `hull:json`) now
  refuses a document nested deeper than **128** levels or an object of more than **100000** keys
  (`limits.json_max_depth` / `json_max_keys`), and in JS a RegExp source over **64 KiB** and a
  `normalize` / `localeCompare` operand over **1 MiB** throw a `RangeError`
  (`limits.regexp_max_source` / `normalize_max_input`; QuickJS patch 0012). Hull cannot tell
  which string came from a request, so these are global ceilings; the defaults are far above what
  real payloads need. See docs/app_api_reference.md "Request concurrency and input caps".

### Added

- **Engine complexity suite in CI** (audit convergence §6.5): `make complexity` runs the listed
  QuickJS and Lua builtins (string, RegExp compile and exec, JSON, Array, TypedArray, Map / Set,
  object properties; Lua table, string, GC and coroutine operations) at sizes n and 2n on
  worst-case-shaped ordinary inputs and requires t(2n) / t(n) < 2.5, printing every ratio. A
  QuickJS or Lua upgrade must pass it.

- **Runtime GPU shader source compiles first in a bounded helper process** (audit convergence
  phase 3, §7.3; docs/design/gpu_compile_helper.md). With `gpu.dynamic_shaders = true`, a built
  binary no longer compiles runtime WGSL in the server first. It spawns itself as a supervisor
  before its sandbox applies. For each compile, the supervisor starts a fresh worker, which
  initializes the GPU, applies its own sandbox (macOS: Seatbelt with no network, no spawning,
  no file writes and no `$HOME` reads; Linux: NO_NEW_PRIVS, a Landlock domain that can only read
  the system trees and use existing device nodes, and a seccomp filter against exec and network
  sockets) and compiles the source on a
  smaller stack than the server's, under rlimits. The worker is killed at its start-up or
  compile deadline, and a reply longer than 512 bytes is refused. Only a source the helper
  compiled cleanly is then compiled in the server, so a source that hangs, crashes, recurses or
  exhausts memory takes down the worker, not the server. On Metal the server's compile after
  the helper reuses the system shader cache (0.006 s for a shader whose cold compile takes
  0.31 s). The app sees `shader_error` when the compiler refuses a source and `compile_timeout`
  when the helper passes its deadline or the run stops. It sees the new `shader_helper_failed`
  when the helper crashed, sent a bad reply or is gone; the sandboxed server cannot start
  another, so later compiles also fail. Verdicts are cached by source hash: all in memory, and
  OK ones on disk in the new sealed cache kind `gpu-shaders` (`HULL_NO_GPU_SHADER_CACHE`, off
  under `--verify-sig`). A cache miss charges `HL_GPU_HELPER_UNITS` (about 4.2M) before the round
  trip. `gpu.compile` is still synchronous; the wait is bounded by the deadlines and by the run,
  which can cancel it. Shaders embedded at build time and `hull build`'s shader check are
  unaffected and compile in-process.

### Fixes

- **The GPU shader policy holds from the app's first line; helper verdicts bound memory**
  (audit convergence §7.3). The confirming audit of the build-time shader policy and the
  compile helper found:
  - **The app's top level ran with no shader policy.** serve.c set the policy only after the
    manifest was applied, but the GPU context reached the runtime before the top level ran, so
    a top-level `gpu.compile` of any source (for example source a request had stored in the
    database) compiled in-process in a built `--with=gpu` app, with no policy and no helper.
    The policy is now set at GPU init (`hl_cap_gpu_init_shader_policy`: embedded-only in a
    built binary), before the app loads; `gpu.dynamic_shaders` is raised only once the manifest
    is applied, so runtime source is refused at the top level even with the opt-in (compile it
    from a handler or `app.main`). A context left without a policy (`HL_GPU_SHADERS_ANY`) now
    refuses source it did not embed when its VFS holds a built binary's files, and an unknown
    mode is refused.
  - **A helper verdict did not bound memory.** A worker's memory is now capped at
    `HL_GPU_HELPER_MEM_BYTES` (1 GiB; the measured peak compiling the largest shaders in the
    test suite and the examples is 23 MiB on Apple M1 Max / Metal): on macOS the supervisor
    reads the worker's footprint (`proc_pid_rusage`) every 5 ms and kills it above the cap; on
    Linux `RLIMIT_DATA` is the cap plus the compile stack (was 8 GiB). Either way the source is
    refused with `shader_helper_failed`, and the server and the supervisor keep going.
  - **The worker's stack could exceed the server's.** The server now asks the helper for at
    most 7/8 of the stack its own compile thread can get (`hl_gpu_compile_stack_available`, the
    request carries it, and it is part of the verdict's cache key), and refuses to compile a
    helper-admitted source on a thread smaller than what the worker had.
  - **Release binaries honoured `HULL_TEST_GPU_HELPER`**, whose `accept` hook made the worker
    vouch for any source and sealed the OK into the disk cache. The hooks are compiled only with
    `-DHL_GPU_HELPER_TEST_HOOKS` (the unit tests' own copy of `cap/gpu_helper.c`, and
    `make HL_GPU_HELPER_TEST_HOOKS=1` for the GPU e2e).
  - **Linux worker sandbox:** seccomp also refuses `io_uring_setup` / `_enter` / `_register`
    (`IORING_OP_SOCKET` made a socket without `socket()`), and on Landlock ABI 4+ TCP bind and
    connect are handled with no rule granting them. The worker sandbox is defence in depth, not
    a boundary against a naga memory-corruption exploit: the server compiles an accepted source
    again itself.

- **No MySQL / Postgres session state crosses runs, roles included** (audit convergence §7.1).
  Three gaps the per-entry session reset left: (1) `COM_RESET_CONNECTION` leaves an active
  MySQL role and the current database as they were, and a role set through `PREPARE` from a
  user variable or by a `CALL`ed procedure, or a `USE`, gets past the session-statement
  refusal, so each carried into later entries. A new connection now reads `CURRENT_ROLE()`
  (MySQL 8.0+, MariaDB 10.0.5+) and `DATABASE()` once; every reset reads them again in its
  `SET NAMES` round trip and, only when they changed, puts the login's back (`SET ROLE <list>`
  / `SET ROLE NONE`, then `USE`, which MySQL needs after `SET ROLE` to see the database's
  privileges again). (2) In JS, a request's continuation run in another request's drain
  read that request's session (user variables, `set_config` GUCs, the time zone): the drain
  reset only when a transaction was open. It now resets the used connections whenever it
  switches from one run's jobs to another's, and back. (3) A connection marked broken with its
  socket still open was only forgotten at the reset, so the server kept its session (and any
  lock a procedure took) until the slot's next call; it is closed now, on MySQL and Postgres.
- **An app compiling a few helper-based GPU shaders no longer fails to load** (audit 42). The
  audit 41 compile charge counted every word as if call-inlined code compiled as slowly as
  written code, so an ordinary domain-warp shader (main calling `pattern()` 6 times, `pattern`
  calling `fbm()` 5 times, `fbm` looping over a simplex noise; ~0.11 s to compile on Metal) was
  charged ~63M of the 100M default budget. Written words and statements keep their rates; the
  words and statements inlining adds are charged at `HL_GPU_WGSL_INLINED_WORD_UNITS` (256) and
  `HL_GPU_WGSL_INLINED_STMT_UNITS` (64), so that shader now costs ~6.7M. A source past an inlined
  refusal bound is still charged the extra at the written rates, and the refusal bounds are
  unchanged.

- **A nested dollar quote in a DO body no longer hides a session statement** (audit
  convergence §7.1, found by `fuzz_sql_kw`). The Postgres session-SQL refusal reads a
  dollar-quoted body raw, but raw a `$` was a word character, so the `$` that closes a nested
  quote glued it to the next word: `DO $d$ BEGIN EXECUTE $q$SET ROLE admin$q$; END $d$` read as
  the word `q$set` and was allowed, as were `LISTEN`, `RESET ROLE`, `SET SESSION
  AUTHORIZATION` and `PREPARE TRANSACTION` spelled that way (and after a backslash, which makes
  the whole text raw). Read raw, a `$` now ends a word. A word that starts with a digit now ends
  where a Postgres number does (at a byte that is not a digit or `_`): `8$$` is `8` and a dollar
  quote to the server, and the classifier read the `'` inside that quote as a string opener
  and skipped the statement after it. The session reset at the entry boundary already undid
  such a change when the entry ended. The fuzzer's case oracle now keeps Postgres dollar-quote
  tags as written (they are case-sensitive: `$a$` is not closed by `$A$`), and a new oracle
  appends a nested-dollar-quote `SET ROLE` that must be refused.
- **A planted SQLite virtual table could read `_hull_*` tables through `hull/search`** (audit 40).
  The audit 39 open-time check read only views and triggers, but a virtual table is stored as
  `type='table'`. An FTS5 table named like a search index with `content='_hull_sessions'` was
  queried by `search.query`, with the stdlib's trust set, and FTS5's own read of its content
  table returned the reserved table's rows to app code. Opening a SQLite database now also
  checks every virtual table (`hl_cap_db_vtab_definition_ok`): an app virtual table may not name
  a `_hull_*` object anywhere in its definition (an fts5 `content=`, an `fts5vocab` over a search
  index), and a `_hull_*` one must be a search index exactly as `search.create_index` writes it
  (`_hull_fts_<ident>`, fts5, `id` + columns, only tokenize / content / content_rowid, content
  naming an app table); anything else refuses the open, naming the table. Second layer:
  `hull/search`'s own SQL now runs untrusted for the authorizer (`HL_DB_NS_STDLIB_SCOPED`; the
  text check is still waived), since it touches only its `_hull_fts_*` tables, so a read an index
  prepares during a search cannot reach another `_hull_*` table. The authorizer's FTS exemption
  covers only names search can make (`_hull_fts_` + an identifier), and creating a `_hull_fts_*`
  virtual table under any module but fts5 is refused. Also (DuckDB, Low): the open-time check of
  stored objects reads CHECK constraints too - DuckDB accepts `CHECK (sleep_ms(1000) IS NULL OR
  x > 0)`, which ran on every insert past the text check.

- **A JS Proxy `ownKeys`, a `JSON.stringify` replacer array or a regexp compile could hold the
  event loop past every limit** (audit 39). Each was one builtin call with nothing charged and
  nothing polled. QuickJS checked a Proxy `ownKeys` result for duplicates (and against a
  non-extensible target) with a linear search per key, O(n^2): 200k keys took 8 s in one
  `Reflect.ownKeys`, 1M about 200 s inside the 64 MB heap. The checks now go through a hash
  index, linear, and each key is charged. The replacer-array loop of `JSON.stringify` charged
  nothing for holes (`a.length = 1e8; JSON.stringify({}, a)` ran 4 s under a 1 s deadline; up to
  2^32 - 1 iterations); each index is now charged and the loop stops at a trip. A forward
  `\k<name>` made the regexp compiler rescan the whole pattern once per reference
  (`new RegExp('\\k<a>'.repeat(20000) + '(?<a>x)')` took 5 s); one scan is now cached, every
  group-name lookup is charged, and a compile stopped by the budget raises the uncatchable
  interrupt instead of a SyntaxError. The sweep also charges `RegExp.prototype[Symbol.split]`
  per position and the `JSON.parse` reviver walk per element (an earlier reviver call could grow a
  later array to 2^32 - 1). Covered by the `js_audit39` cases in `test_js` (QuickJS HULL PATCH 0005).
- **A chain of shader declarations could still crash the process past the GPU pre-checks**
  (audit 38). naga orders a module's declarations with a recursive depth-first walk, one stack
  frame per declaration a declaration names, before anything else runs; a chain in which each
  `const`, `override` or function names the next one declared after it - every expression,
  block and type in it shallow - overflowed the event loop's stack (SIGSEGV): `const` chains
  survived 25000 links and crashed at 30000, `override` 10000 / 40000, functions each calling
  the next 20000 / 50000, all under the 1 MiB source cap (Apple M1 Max / Metal). `gpu.compile` /
  `gpu.load` now refuse (`shader_error`, before wgpu) a source whose longest chain of
  module-scope declarations naming one another - const, override, var / let, alias, struct,
  const_assert, and functions through the callees and globals their bodies name, with
  parameters and block-scoped locals shadowing as WGSL scopes them - exceeds 2048
  (`HL_GPU_WGSL_DECL_CHAIN_MAX`), counted in any declaration order; a cycle counts as too long.
  The check is one linear scan plus a sort; names are resolved by sorting and binary search, and
  the audit-37 type check now does the same instead of an unseeded hash table that colliding
  names could make quadratic. The examples' and docs' shaders are unaffected.
- **A Lua app could replace functions the stdlib calls on a shared module table** (audit 43).
  `require` returned the one cached table of each module to app code and to stdlib chunks
  alike, and those tables were writable. totp calls `sealbox.seal(keyring(), secret, ctx)` /
  `sealbox.open(keyring(), blob, ctx)` by field lookup at call time, so an app that declared
  `hull/crypto/sealbox` and `hull/web/middleware/totp` and assigned its own `sealbox.seal`
  had totp hand its function the keyring and every TOTP secret; the same held for every stdlib
  module both sides reach (`hull.crypto`, `hull.json`, `hull.encoding`, `hull.crypto.otp`, ...)
  and for the `hull` global (`hull.async` / `hull._spawn` received the stdlib's task closures
  and their arguments). App code now gets a read-only VIEW of every `hull.*` module: reads go
  through to the real table, an assignment raises, a table read from it (`encoding.hex`,
  `compute.async`, `jobs.RETRY`) is a view too, `rawset` changes only the view, `pairs` / `#`
  / `==` / `tostring` work, the metatable is locked, and `require(x) == require(x)` still
  holds. The stdlib keeps the real tables, and its own `hull` binding; jobs' chainable calls
  return the view. App code that assigned into a stdlib module (monkey-patching) now gets an
  error; tests use the module's `hull._test_hooks` seam, as JS already does.
- **`hull test` ran a test file with stdlib privilege under a relative app directory named
  `hull.*`** (audit 42). The Lua runner loaded `<app>/tests/test_x.lua` by its path, so
  `hull test hull.evil` - run from the parent of a repo cloned under that name - gave the file the
  chunkname `@hull.evil/tests/test_x.lua`, which passed the stdlib's `hull.` prefix test: the test
  file read and wrote `_hull_*` tables (the SQL check and the SQLite authorizer's trusted flag
  both waived) and required `hull._template` / `hull.db._internal_conn`. JS had the same with a
  directory named `hull:*`, for the test file and the app entry (a `hull:` module name). Test files
  and the JS entry now load under an explicit `./` path, as the Lua entry already did, and as a
  second line a chunk or module name that contains a path separator is never stdlib
  (`hl_lua_source_is_stdlib`, `hl_js_name_is_stdlib`): stdlib modules are named `hull.web.csrf` /
  `hull:web:csrf`, never by a path.
- **A retyped `sqlite_schema` row slipped past the SQLite open check** (audit 41). The check
  that refuses a database file holding a view, trigger or virtual table that reaches a `_hull_*`
  table selected rows with `type IN ('view', 'trigger', 'table')`, compared case-sensitively.
  SQLite builds the schema from each row's `sql` and checks `type` only without case, so a file
  edited through `writable_schema` to say `View`, `TRIGGER` or `Table` was skipped by Hull and
  still loaded the object. The check now reads every row with SQL and classifies it from the text
  (CREATE [TEMP] TABLE / VIEW / TRIGGER, CREATE VIRTUAL TABLE, CREATE [UNIQUE] INDEX, past
  comments; `hl_cap_db_schema_sql_kind`), applies the view / trigger / virtual-table rules by
  that kind, and refuses the open when the text is not one of those or the `type` is not exactly
  the lowercase value SQLite itself writes. A table is held to the virtual-table rule by its text,
  or a stored rootpage of 0. Ordinary databases - tables, indexes, views, triggers, AUTOINCREMENT,
  ANALYZE statistics, hull/search indexes - open as before. Covered by `hull_cap_db_audit41` in
  `test_db`.
- **The app running under `hull dev --agent` could forge what `hull agent` serves as Hull's
  output** (audit 37, both runtimes). Round 36 bound the `.hull/` sidecars to the live session
  by a nonce kept under `$HOME/.hull/dev-sessions/<pid>` - and also written into
  `.hull/dev.json`. An app whose manifest granted `fs = { read = {".hull/"}, write =
  {".hull/"} }` read the nonce and `session_pid` from dev.json and rewrote
  `.hull/last_error.json` (with the nonce) and `.hull/discovery.json` (checked only by
  `session_pid`, streamed raw); `hull agent errors`, MCP `hull_errors`, the agent API `/errors`
  and `hull agent inspect` then served its text - prompt injection to an AI agent through a
  trusted channel. Three changes. **No secret in the app tree:** dev.json now carries only
  public fields (port, pid, start time, supervisor pid). **Every sidecar carries a MAC**
  (HMAC-SHA256 through the cap HMAC entry points, `include/hull/shared/dev_session.h`) keyed by
  the `$HOME`-only nonce, over a fixed label, the sidecar kind, the canonical app directory, the
  supervisor pid and the exact content: dev.json (the supervisor), last_error.json (the served
  child, which takes the key from `HULL_DEV_SESSION`, overwrites the value in the process's
  environment block, unsets it before app code runs, keeps it only in C memory and zeroes it
  once the app has loaded) and discovery.json (the publisher, whose tool VM gets only the MAC,
  as the document's last member `session_mac`). `hull agent` verifies it in constant time
  against the `$HOME` key before serving anything, and otherwise reports "ignored: not written
  by a live `hull dev --agent` session"; a sidecar copied into another tree does not verify
  there. **App code cannot touch `<app>/.hull`:** the fs policy refuses a grant of it (the
  manifest fails to load) and every caller path naming it, in any letter case
  (`reserved_path`; fs.read / write / stat / list / mmap / delete, `compute.stream` file output,
  blob roots and `db.open` file DSNs all select through it); the resolver refuses stepping into
  it from the app root through a symlink or another spelling (by inode); `fs.list` of the root
  leaves it out; Seatbelt denies it after every allow; OpenBSD unveils it with no permissions
  (Landlock cannot take away a parent's grant, so on Linux the capability layer is the
  boundary). Also: a new session prunes the `dev-sessions` records of supervisors that are gone
  (a reused pid would otherwise still verify a dead session's stale sidecars), and
  `hull agent inspect` escapes DEL and C1 controls in both its live and standalone output.
- **The Linux thread-sandbox sync could report success with a thread left unrestricted, and a
  cosmo build sandboxed only the main thread** (audit 43). Three gaps in the audit 42 change
  (#986). **A failed send was taken for a thread that had gone:** where the kernel has no
  Landlock TSYNC, `unveil(NULL, NULL)` signals each other thread to restrict itself, and any
  `tgkill` failure counted the thread as gone - so under `prlimit --sigpending=0` (EAGAIN: the
  real-time signal cannot be queued) a pre-existing thread kept full filesystem reach while the
  sandbox reported itself complete. Only ESRCH means gone now; any other failure leaves the
  thread in the tally, which counts it while `/proc/self/task/<tid>` still lists it, and
  `hl_sandbox_apply` refuses to start (unless `--allow-degraded-sandbox`). **The round cap
  passed for done:** the list-and-signal loop gives up after 16 rounds; if threads were still
  appearing then, it returned the count of those it had reached. It returns "unknown" (-1)
  now, which refuses the same way (`vendor/pledge` HULL PATCH 0004, docs/pledge_patches.md).
  **A cosmo APE's pledge / unveil are per-thread** (Cosmopolitan's libc, not patched), and
  two threads could exist before phase 2: the run watchdog, started when the app's top level
  was loaded, and the WASM watchdog, started when the top level ran guest code
  (`compute.instance` / `compute.call` at load). Both kept their phase-1 permissions there.
  The runners now defer the run watchdog's thread until phase 2 is in place
  (`hl_run_watchdog_defer` / `_release`); the top level's deadline is still enforced
  meanwhile - `hl_run_watch_stopped` compares it with the clock itself - and the JS top level,
  which ran with no wall-clock deadline at all, now arms one as Lua's does. The WASM watchdog
  thread is stopped and joined just before phase 2 (`hl_wasm_watchdog_quiesce`) and the next
  guest call starts a new one, inside the sandbox. As a backstop, a cosmo build on Linux
  refuses to start (unless `--allow-degraded-sandbox`) when `/proc/self/task` lists more than
  one thread as the sandbox applies. Tests: `tests/sandbox_violation.c`
  `sandbox_audit43.sigpending_exhausted` / `round_cap_fails` (in the no-TSYNC build),
  `tests/e2e_sandbox.sh` Test 9 (`threads: single` for a server and a CLI whose top level runs
  WASM; a top-level loop stopped by `--max-run-ms` in both runtimes).
- **A wide shader could hold the event loop for minutes in its compile** (audit 40). Every GPU
  pre-check bounded a depth; none bounded how much code a shader is, and Metal's compiler
  (MTLCompilerService, behind pipeline creation) takes time that grows faster than linearly with
  the code in one function: one entry with N `let vK = o[K] * 3u;` followed by N `s ^= vK;` -
  every expression three deep - took 4.6 s at N = 4000 and 343 s at N = 30000 (957 KB, under
  the 1 MiB cap), charged ~120k units. The loop waited in a plain `pthread_join`, so neither the
  run deadline nor a tripped budget ended it, SIGTERM waited, `gpu.async` dispatches blocked on
  the device mutex, and a failed compile could be retried freely. Three layers. **Size bounds:**
  `gpu.compile` / `gpu.load` refuse (`shader_error`, before wgpu) a function body over 2048
  words (identifiers, keywords and numeric literals; `HL_GPU_WGSL_FN_WORDS_MAX`), 512 let / var /
  const declarations or 1024 statements, and a module over 4096 words or 2048 statements
  (module-scope `var` initializers count; folded `const` / `override` / `alias` / `struct` do
  not). Measured on Apple M1 Max / Metal, every shape tried - live values, independent stores,
  wide array constructors, dependent chains, code split over functions, `var<private>` tables -
  compiles in about 1 s or less within them (the measurements are in `include/hull/limits/gpu.h`);
  the shipped shaders are under 400 words. **Charge:** a compile also costs 4096 units per word,
  1024 per statement and 32 per declaration squared per function, whether it compiles, fails or is
  refused - a shader at the bounds costs ~18M units, so a loop of them trips the default budget
  within a handful. **Deadline:** the loop now waits on a condition variable, asking the run every
  10 ms (`hl_db_budget_charge(0)`, as every GPU wait) and giving up after
  `HL_GPU_COMPILE_TIMEOUT_MS` (10 s). A compile past either is abandoned (`compile_timeout`): its
  detached thread owns copies of the source and name and a device shadow, releases the pipeline it
  makes, and until it finishes the device refuses compiles, dispatches, pipelines, writes, reads and
  copies (`gpu_busy`). `hl_cap_gpu_destroy` waits up to 5 s for it, and past that leaves the
  backend's device and instance unfreed rather than free them under the thread.
- **A host allowlist could be passed with an IP literal the dial reads as another address**
  (audit 42). `hl_host_match` read an IP literal with `inet_pton`; the connection then hands the
  same string to `getaddrinfo` or Keel's `kl_sockaddr_parse`, and the two do not agree on every
  spelling. On Cosmopolitan (the released `hull-cosmo`) `inet_pton` reads a leading-zero octet as
  decimal and `getaddrinfo` as octal, so with `hosts = { "177.0.0.0/8" }` a fetch of
  `http://0177.0.0.1/` was checked as 177.0.0.1 and dialled 127.0.0.1 (`012.0.0.1` reached
  10.0.0.1). An exact entry spelled like the URL host, or `*`, passed hex (`0x7f.0.0.1`),
  shorthand (`127.1`) and single-integer (`2130706433`) forms that a resolver reads as loopback on
  every libc. The matcher now reads only the one spelling every parser reads the same way
  (`hl_host_ip_canonical`): IPv4 as four decimal octets 0-255, at most three digits, no leading
  zero but a lone `0`; IPv6 as 1-4-digit hex groups with at most one `::`, an optional IPv4 tail
  in that form and an optional `%zone` (never part of a CIDR match). A host that looks like an IP
  literal (it contains `:`, or every dot-separated label is decimal digits or `0x`-hex) but is not
  canonical matches no pattern at all, `*` and an identical exact entry included
  (`hl_host_literal_ok`), so it never reaches a dial; a CIDR's network must be canonical too. This
  gates `http.fetch`, `ws.connect`, `smtp.send`, `databases.dynamic.hosts`, `kv.dynamic.hosts` and
  the `hull.ssh` grants. Write IP grants and URLs in that form (`127.0.0.1`, `2001:db8::1`).
  Three Lows ride along: a Lua query key is pushed with its decoded length, as JS does
  (`?admin%00x=1` was the key `admin`); every entry point (serve.c, serve_cli.c, the app context)
  registers the app root at startup (`hl_fs_reserve_root_path`), so `.hull` is reserved from the
  dev-mode disk loaders in an app with no fs grant (only an fs policy compile registered it, and a
  `templates -> .hull` symlink read the dev sidecars where the kernel sandbox does not hide it); and
  `fs.write`'s temp file opens `O_CREAT|O_EXCL|O_NOFOLLOW` (`HL_FS_OPEN_WRITE_EXCL`), never an
  existing file or a symlink at its name.
- **A lost MySQL connection with autocommit off or a table lock reconnected into autocommit**
  (audit 41). The backend refused to replace a broken connection only when its last status had
  IN_TRANS, and `session_held` read 0 while the connection was broken. Right after `SET
  autocommit = 0`, `LOCK TABLES`, or a COMMIT made with autocommit off, IN_TRANS is clear: the
  call that met the dead socket (server restart, KILL, `read_timeout`) failed once, the next one
  reconnected into a fresh autocommit session with no lock, and waits were allowed meanwhile -
  measured on MySQL 8.4, the retried INSERT autocommitted and the later ROLLBACK reported success
  with the row left, and under LOCK TABLES other sessions read the "locked" table while
  `hull.sleep` was allowed. A connection lost with autocommit off, LOCK TABLES (or a global read
  lock, or FLUSH TABLES ... FOR EXPORT), LOCK INSTANCE FOR BACKUP, a MariaDB BACKUP LOCK / STAGE
  or an XA transaction now refuses every call, and still counts as held for the wait gates, until
  the app ends that state - ROLLBACK (answered without being sent, as for a lost transaction; with
  autocommit off the next connection is opened with autocommit off again), `SET autocommit = 1`,
  UNLOCK TABLES / INSTANCE, BACKUP UNLOCK / STAGE END, or XA COMMIT / ROLLBACK (sent on the new
  connection, since a prepared XA transaction outlives the session) - or the entry ends, when the
  stale-transaction guard forgets it and the next call reconnects. Related Medium: a statement
  that failed outside a transaction after changing the session - a `CALL` whose procedure ran
  START TRANSACTION or `SET autocommit = 0` and then raised, or an earlier statement of a
  multi-statement text - left the status read before it (an ERR carries no status flags): the
  next request's acknowledged write was rolled back by its end guard, and in the autocommit
  variant a handler parked and had the session reset under it. Any server ERR outside a
  transaction is now followed by COM_PING to refresh the status. Lows: the session tracker read
  a `--` followed by a form feed, vertical tab or other control byte as code, though MySQL takes
  it as a comment to the end of the line, so a release word there cleared a lock still held
  (`hl_sql_scan_words` now follows each dialect's rule: MySQL's before any byte <= 0x20 or DEL,
  to LF; Postgres's always, to LF or CR); a server whose global autocommit is off (`SET GLOBAL
  autocommit = 0`, `init_connect`) still reported autocommit on, so every write not committed by
  hand was rolled back by the guard - each connection now sets `autocommit = 1` after the
  handshake and after COM_RESET_CONNECTION; FLUSH TABLES ... FOR EXPORT and MariaDB BACKUP LOCK /
  BACKUP STAGE are tracked as held session state (the guard closes a session left in a backup
  lock or stage rather than trust a reset to end it). Postgres: a reconnect that drops a
  session-level advisory lock is logged as a WARN, not refused - advisory locks do not count for
  the wait gates. Covered by `tests/lib/hull_db_session_audit41.sh` (both runtimes, in
  `e2e_mysql.sh`) and `test_mysql_conn` / `test_db_backend`.
- **A DuckDB `-d` database failed every commit on its second start under the Linux sandbox**
  (audit 43). The kernel sandbox granted a `-d` database's sidecars only under SQLite's names
  (`-wal` / `-shm` / `-journal`). DuckDB unlinks `<db>.wal` at every checkpoint - each shutdown
  included - and the next commit creates it again, so once the database existed every commit
  failed with `Cannot open file "...x.duckdb.wal": Permission denied`, as did the first commit
  after a `CHECKPOINT` in the first run. Landlock grants existing inodes and directory trees only,
  with no per-name rule, so on Linux the database's directory is now granted read + write +
  create - never the app directory or an ancestor of it, the app's `.hull`, `/`, `$HOME` or above,
  or a world-writable directory (`hl_sandbox_duckdb_dir_grant`); a database stored in one of those
  gets a WARN telling the operator to give it a directory of its own (`-d
  duckdb://data/app.duckdb`), and the app tree stays read-only. OpenBSD's unveil and macOS's
  Seatbelt match names, so there the four sidecars (`.wal`, `.wal.checkpoint`, `.wal.recovery`,
  the `.tmp/` spill directory) are granted by name and the directory stays unwritable (Seatbelt
  granted none of them before). Covered by `sandbox_audit43.duckdb_*` in
  `tests/e2e_feature_duckdb.sh` and `test_sandbox_grant`.
- **Email change could probe whether addresses exist, without limit** (audit 33, both
  runtimes). A taken target address is answered 409 `email already in use`, and that check ran
  before the account's email-change request limit, so a signed-in user could test any number of
  addresses. It now runs after that limit (and before the per-recipient one, so a probe does
  not spend the address owner's mail allowance). `docs/app_api_reference.md` said email change
  answered alike for taken and free addresses; it now says what it does.
- **A runtime refusal could undo a workflow, dead-letter unsent mail or lose its code in
  `retry.run`** (audit 39, both runtimes). Round 38 hands a job whose handler failed on a `busy`
  refusal back uncounted; three stdlib paths broke that. **Workflows:** on the last attempt the
  workflow wrapper ran the saga compensations before rethrowing, and the error kept its `busy`
  code, so the job was handed back and re-run - and the replay returned the memoized results of
  the steps the compensations had just undone, ending the workflow `done` with its side effects
  reverted (a charge refunded, the shipment made). A `busy` refusal is now rethrown before any
  compensation runs; a workflow whose compensations ran never carries a refusal code (its
  outcome is final); and `ctx.step` no longer replays a compensated step as done outside a
  compensation run - the workflow is dead-lettered instead. **Email:** the postmark /
  sendgrid / resend providers wrapped a refusal as `delivery_failed`, so jobs spent attempts and
  dead-lettered mail that was never attempted; they now rethrow it with its code, as the smtp
  provider does. **retry.run:** the Lua twin re-raised at level 1, prepending `hull.retry:N: `
  (the refusal prefix then no longer matched, and ordinary errors were double-prefixed); it
  re-raises at level 0 now, and neither runtime retries a refusal any more (`wait_refused`
  recurs every time; `busy` is left to the caller, so jobs hands back and the outbox gives its
  claim back). **Bounded hand-backs:** the code is one an app can also produce (a Lua error string
  starting `[hull:busy] `, a rethrown parsed remote `{ code: "busy" }`), so a job is handed back
  at most 20 times in a row per worker process, each a second longer than the last (capped at
  30 s); the next busy failure is counted like any other error.
- **Linux worker threads ran outside the kernel sandbox** (audit 42). The kernel attaches a
  seccomp filter and a Landlock domain per thread, and the vendored pledge polyfill installed
  both on the calling thread only. Both runners created the worker pool - whose threads run
  `worker.dispatch` VMs, parse Postgres / MySQL `db.async` replies and run `compute.async`
  WASM - before either sandbox phase, so those threads had no seccomp filter and no Landlock
  domain, and since threads share one address space a memory-safety bug in one escaped the
  sandbox for the whole process. Every seccomp filter is now installed on all threads with
  `SECCOMP_FILTER_FLAG_TSYNC`; the Landlock domain reaches existing threads through
  `LANDLOCK_RESTRICT_SELF_TSYNC` where the kernel has it (Landlock ABI 8+), and otherwise each
  thread restricts itself from a signal handler; a thread that cannot be reached (its signals
  blocked) makes the sandbox refuse to start unless `--allow-degraded-sandbox`. The pool's
  workers also start on first use, inside the sandbox. A pool thread's own connection to the `-d`
  database now needs that database's WAL / SHM files granted, so the Linux sandbox unveils
  them (they worked before only because the pool ran outside the sandbox). The `[sandbox] applied` log line now
  ends `threads: single|tsync|signal`. vendor/pledge patches 0003 / 0004, see
  docs/pledge_patches.md.
- **Log and terminal escaping passed C1 control characters through** (audit 42). The shared
  escapers (log records, `hull test` output, the tool VM's writers, a WASM guest's log
  message) wrote U+0080-U+009F (UTF-8 `C2 80`-`C2 9F`) and stray `0x80`-`0x9F` bytes raw; a
  terminal in 8-bit mode reads `0x9B` as CSI and `0x9D` as OSC. They are written as `\xNN` per
  byte now; other UTF-8 is unchanged.
- **An app could kill the process by truncating a database file SQLite holds open** (audit 33,
  both runtimes). SQLite maps a WAL database's index (`<db>-shm`) `MAP_SHARED` in every
  connection, and that mapping is not one of the fs.mmap SIGBUS guard's: `compute.stream("m",
  input, {file = "data/app.db-shm"})` with an `fs.write` grant on `data`, or an `fs.write`
  through an in-root symlink to it, truncated the file in place and the next query died of
  SIGBUS - every connection with it. Every connection the SQLite backend opens now registers
  its database file (`cap/db_live_files.c`), and the fs capability refuses, with
  `database_file_in_use`, to truncate or rewrite in place (`hl_cap_fs_open_write_fd`, which
  compute.stream and the in-place `fs.write` use), replace by rename (`fs.write`, `tar.extract`)
  or delete a file whose device and inode are a live database's or its `-wal` / `-shm` /
  `-journal`'s - a replaced or removed sidecar splits the WAL index or loses committed
  transactions. An in-place write to a leaf NAMED like a sidecar is refused whatever it is.
  Covered by `make e2e-db-live-files` and `test_fs`.
- **A symlink beside a built binary could replace its app or move its app directory** (audit
  40, both runtimes, both runners). With no entry argument a built binary passed its embedded
  entry name (`app.lua` / `app.js`) through `realpath()` and took its app directory from the
  result, and the entry loaders looked the entry up by the resolved file's basename, reading
  it from disk on a miss. So `app.lua -> planted/evil.lua` in the working directory ran
  `evil.lua` as the app (under its own manifest), and `app.lua -> /other/app.lua` ran the
  embedded code with the sandbox grant, the default `data.db`, migrations and the fs root all
  moved to `/other` - without `--verify-sig` nothing checked either. A built binary now names
  its entry by its embedded key under `realpath(".")` and never resolves it on disk, its app
  directory is its working directory, and both entry loaders (`hl_lua_load_app`,
  `hl_js_load_app`) refuse the disk fallback whenever the app VFS is embedded
  (`hl_vfs_embedded`). `hull app.lua` / `hull dev` are unchanged. Covered by
  `make e2e-embedded-entry`.
- **`--vm-thread`: one native call stuck past its deadline no longer holds the server**
  (audit convergence phase 5, design §6.3 phase 1; off by default). With `--vm-thread`, the
  manifest's `limits.vm_thread` (JS `limits.vmThread`) or `HULL_VM_THREAD=1`, the app VM's
  entries - handlers, middleware, SSE / WebSocket callbacks, timers, every resumed wait - run
  on a dedicated thread, which the event-loop thread hands each one to and waits for (a baton:
  still one run at a time, no change for app code). When a run is still going a grace period
  (`--vm-thread-grace-ms`, default 1 s) past its deadline - a native call that ignores the run
  watchdog's stop flag - the loop thread abandons it: the request is answered 503 (at once on
  plaintext HTTP/1.x), new connections are answered 503 until the call returns, and the run is
  then failed and the server serves again. Still stuck after `--vm-thread-ceiling-ms` (default
  60 s), the process exits with status 75 so a supervisor restarts it. Design, coverage and
  limits (TLS listeners get no standby answers; Keel's own work waits during standby) in
  `docs/design/audit_convergence_vm_thread.md`; `make e2e-vm-thread`, and
  `make e2e-vm-thread-all` runs the server suites again with every entry on the VM thread.
  Test hook `hull._test_native_sleep` / `hull._testNativeSleep` exists only under
  `HULL_TEST_NATIVE_SLEEP=1`.

- **A workflow step whose result could not be stored ran its side effect on every retry**
  (audit 41, both runtimes). `ctx.step` ran `fn`, then encoded the result and inserted the
  step memo; a result the encoder refuses (a cyclic Lua table, a JS BigInt or cycle) or one
  over MySQL's 64 KiB TEXT limit (a large remote reply) failed after `fn` had run, the attempt
  failed, and every retry ran `fn` again until `max_attempts` - a charge made five times. The
  result now goes through the same guarded, size-checked encoder as a job result
  (`result_json` / `resultJson`); one that cannot be stored records the step as `unstored`
  (its reason, made storable, in the memo row), and the workflow compensates - the step's own
  compensation included - and dead-letters once with `step '<name>' ran but its result cannot
  be stored: <why>`. A replay never calls `fn` again, even when the body catches the error;
  `jobs.retry` deletes the marker, so an operator's retry runs the step again. A crash between
  `fn` and the insert is still at-least-once. Also: `jobs.signal` refuses a payload whose
  JSON is over 65534 bytes on MySQL (a 65535-byte one was stored, then failed the wait's
  `"S" .. payload` memo on every run); search's `tokenize` must be a primitive string (an
  object passed the check through one `toString` and was spliced into the SQL through a
  second); Lua oauth treats a JWKS body that is not JSON as a failed fetch, as JS did;
  `totp.init` refuses more than 32 `recovery_codes`; `session.login_handler`'s audit-metadata
  scrub matches keys without case, and Lua runs the app's `audit_metadata` inside its pcall
  (it raised after the session row and Set-Cookie were made); and the idempotency fingerprint
  is versioned (`2:` + hex) and length-prefixes method / path / query / body, so a NUL can no
  longer make two requests hash alike. A key stored by an earlier version (bare hex) is still
  compared with the old form until it expires, so an upgrade does not answer a retry 409.
  Covered by `lua_stdlib` / `js_stdlib` `jobs_hooks_audit41` and `stdlib_audit41_suite`, the
  idempotency middleware suites, and the audit 41 phase of `tests/e2e_mysql.sh`.
- **DuckDB SQL could hold the event loop for as long as it asked** (audit 38). The DuckDB
  backend runs a statement task by task and stops it at a tripped budget or run deadline, but
  `duckdb_interrupt` only stops the NEXT task, and `sleep_ms(ms)` (and `pg_catalog.pg_sleep`,
  a macro over it) blocks inside one: with a budget tripping at 500 ms, `SELECT sleep_ms(5000)`
  returned after 5 s and `SELECT pg_sleep(4)` after 4 s, and one sleep per row or a huge
  argument held the loop (and a SIGTERM drain) past every limit. Both are refused in every
  spelling (qualified, quoted, any case, inside a macro / view / DEFAULT); DuckDB 1.5.4 has no
  other built-in that waits. A database whose stored view or column DEFAULT calls one (or
  `storage_info`, or a table-name function by value) refuses to open, as a stored table-name
  macro has since audit 37. Two Lows: `nextval` / `currval` take only one `'...'` literal
  sequence name (`nextval(concat('_hu', 'll_jobs_id_seq'))` advanced a stdlib-owned
  sequence; a literal naming `_hull_*` is already the namespace check's), and `read_duckdb`'s
  `table_name` / `schema_name` options likewise. Covered by `test_db`, `test_db_duckdb` and
  `tests/e2e_feature_duckdb.sh`.

- **A locked login address told a registered account from an unknown one** (audit 32, both
  runtimes). An unknown address is counted under a key made from its own spelling (ASCII case
  folded), a known one under its account, whose lookup may fold more (accents under MySQL's
  `utf8mb4_0900_ai_ci`). Failures spread over accent variants therefore locked a registered
  account's row and none of an unknown address's, and `/login` skipped both counter writes
  for an address it found locked - one commit less, visible in the response time. A locked
  address now runs the same statements in a hold mode that leaves the count and the lock as
  they were, so locked and unlocked addresses do the same database work.
- **Request and app text the stdlib stored could fail the write after the side effect**
  (audit 39, both runtimes). Postgres refuses a NUL and text that is not UTF-8 (a lone
  surrogate in JS), MySQL's utf8mb4 columns refuse invalid UTF-8 and more than a TEXT column
  holds, and several stdlib writes came after a step they cannot undo:
  - **idempotency** stored the response AFTER sending it, as raw text. A body echoing request
    bytes made the UPDATE raise after the handler's side effect had committed: the client got
    a 500, the key stayed `inflight` for its 300 s lease (a retry got 409), and a retry after
    the lease ran the handler again (a second payment). The response is now stored BEFORE it
    is sent, body and headers base64 encoded (byte-exact, text every backend accepts), and a
    store that still fails marks the key `unstored`, whose retries get a fixed 409 - never a
    second run. **Stored format change:** a new row has `response_headers = "v2:" ||
    base64(JSON)` and a base64 `response_body`; rows an earlier Hull wrote (a bare JSON object)
    replay as before, but an earlier Hull reading a new row would replay the base64 text, so
    do not roll back across this change while keys from it are live (24 h by default). The
    middleware also never worked on MySQL, where `key` is a reserved word (its CREATE TABLE and
    SELECT were syntax errors, and MySQL gives no TEXT column a DEFAULT): the column is now
    quoted for the dialect, `state` is `VARCHAR(16)`, and on MySQL the body columns are
    `MEDIUMTEXT` (tables made from now on; existing SQLite / Postgres tables are unchanged). A client `Idempotency-Key` that is not printable ASCII is a 400, not a 500, and
    a principal or path the columns cannot store is hashed / made storable.
  - **session / audit-log**: `ua:sub(1, 512)` / `substring(0, 512)` cut through a multibyte
    character, and obs-text bytes in a User-Agent went in raw, so the `_hull_sessions` INSERT
    failed - after `session.rotate` had destroyed the old session, auth-flows had consumed its
    single-use token or burned the TOTP step, OAuth had redeemed its code - and every login
    from that client answered 500; the audit-log write (pcall'd) never recorded the device, so
    `on_new_device` fired on every login. The User-Agent, the client IP (`_request.client_ip`,
    which also keys the auth-flows / TOTP lockout rows), the device fingerprint inputs, and
    audit-log's `kind` / `session_id` / metadata are made storable. `session.destroy` (and
    `destroy_others`' current id) take only a real 64-hex session id: a cookie's `%00`
    decoded to a NUL whose DELETE failed on Postgres, from `rotate` after the token was spent
    and from logout before the clearing Set-Cookie.
  - **jobs** (a round 38 regression): a Lua handler returning bytes that are not UTF-8 (a
    digest) was dead-lettered on every backend, SQLite included, where it had completed
    before, and `ctx.step` raised on such a result. Its JSON is now stored as `"b64:" ||
    base64(JSON)` when it is not UTF-8 (plain JSON otherwise, as before), reads back
    byte-exact in Lua (and as UTF-8 with U+FFFD in JS), and old rows read unchanged.
  - **outbox** `last_error` (an error near 64 KiB failed the outcome UPDATE on MySQL and the
    row was re-leased for ever, uncounted), **attachment** filename / declared type /
    `uploaded_by`, Lua **flash** text / kind, and **email** provider error bodies (copied
    unbounded into the error message; capped at 1 KiB) are made storable. `outbox.enqueue`
    refuses an `idempotency_key` the column cannot store, and **inbox** refuses a NUL in an id.
  The rules (an `__tostring` / getter that throws cannot escape, NULs dropped, invalid UTF-8 /
  lone surrogates as U+FFFD, a byte cap cut on a code point) moved from jobs into the shared
  internal `hull._text.storable` / `hull:_text` `storable`. Covered by the idempotency /
  session / outbox / jobs stdlib suites, `tests/e2e_text_storage.sh` (SQLite) and the audit 39
  legs of `tests/e2e_postgres.sh` / `tests/e2e_mysql.sh` (a trigger refusing the stored
  response proves the key is left processed).

- **`String.prototype.normalize`, `localeCompare` or a regexp compile could hold the event loop
  for seconds in one call** (audit 41). Each did quadratic work inside one builtin call, where
  neither the instruction budget nor the run deadline can stop it. Normalization sorted each run
  of combining marks with an insertion sort and walked back over the run for every character it
  composed: a long run with its marks out of order (ordinary text can have one) took 3.7 s at 80k
  code units, and a 240 KB request body through `localeCompare` held the loop for 8 s. A long run
  is now counting-sorted by class, which keeps the same stable order, and the starter is tracked
  instead of searched for. The regexp compiler rebuilt a class's whole range list for every member
  (a 60k-member class took 7 s), and moved all the bytecode before each `|` (160k alternatives:
  4.9 s) and each lookbehind term. A class now merges its members once, a `--` chain subtracts
  its operands' union once, and the splits and the term reversal are done in one move. The
  bytecode is byte-identical, checked against the old code on 16.5k generated patterns. The `/v`
  string set is hashed with the runtime's key, and its strings of one length are emitted in code
  point order, so the bytecode does not depend on that key. The compile work is charged, so a compile that is
  still large trips the budget uncatchably. The same patch starts each run's interrupt countdown
  from the same point, so `js_audit40.ws_and_sse_frames_are_charged` no longer fails about 40%
  of runs on macOS arm64. Covered by the `js_audit41` cases in `test_js` (QuickJS HULL PATCH
  0010).

- **A MySQL handler that turned autocommit off or ran LOCK TABLES had its session reset
  across its own wait** (audit 40, both runtimes; a regression from audit 39). Audit 39's
  stale-transaction guard resets a session left with autocommit off, LOCK TABLES or an XA
  transaction, and the guard also runs just before a parked handler resumes. Right after
  `SET autocommit = 0` or `LOCK TABLES`, with no statement after it, the server reports no
  open transaction, so the wait gates let the handler park - and the guard reset its session
  when its own `hull.sleep` / `http.fetch` / `db.async` came back: `SET autocommit = 0;
  <wait>; INSERT; ROLLBACK` committed the INSERT and the ROLLBACK reported success, and a
  LOCK TABLES vanished mid-handler, with a WARN blaming "an earlier entry". That state (and
  FLUSH TABLES WITH READ LOCK, LOCK INSTANCE FOR BACKUP - now tracked - and XA) now counts
  as an open transaction for the wait gates: the wait is refused with `wait_refused`, as
  inside `BEGIN`, and the end-of-entry guard still resets what a finished entry left. The
  statement tracker no longer trusts text it cannot read (a `#` comment, an executable
  comment after another comment or in MariaDB's form, a backslash under
  NO_BACKSLASH_ESCAPES): every word of such a statement counts as taking state and none as
  releasing it. Session-level named and advisory locks (GET_LOCK, `pg_advisory_lock`) still
  do not refuse a wait - a failed `pg_try_advisory_lock` looks the same as a taken one - and
  stay shared by every entry on the connection.
- **MySQL / MariaDB / Postgres: session-altering SQL is refused, and every connection an entry
  used is reset at the entry boundary** (audit convergence phase 3, §7.1;
  `docs/design/audit_convergence_sql_session.md`). Hull no longer infers server session state
  from SQL text and status flags: the audit 39-41 trackers (`my_track_session`,
  `pg_track_session`, the `session_held` / `session_dirty` vtable methods, the lost-connection
  held state) are deleted. Instead:
  - App SQL whose point is session state that outlives the statement fails before it is sent,
    with an error naming the statement and the escape hatch. MySQL / MariaDB: `SET autocommit`
    in any spelling, `LOCK` / `UNLOCK TABLES`, `LOCK` / `UNLOCK INSTANCE`, `XA ...`,
    `GET_LOCK` / `RELEASE_LOCK` / `RELEASE_ALL_LOCKS`, `FLUSH ... WITH READ LOCK` / `FOR
    EXPORT`, `BACKUP LOCK` / `STAGE`, `SET SESSION|GLOBAL TRANSACTION ...`, `SET NAMES` /
    `CHARACTER SET`, `SET ROLE`. Postgres: session-level advisory locks (`pg_advisory_lock`,
    `pg_try_advisory_lock`, `pg_advisory_unlock*`; the `_xact_` forms stay allowed), `SET ROLE`
    / `RESET ROLE`, `SET` / `RESET SESSION AUTHORIZATION`, `SET SESSION CHARACTERISTICS` /
    `default_transaction_*`, `set_config()` of those, `LISTEN` / `UNLISTEN`, `PREPARE
    TRANSACTION`. The check is conservative: any statement of a multi-statement text counts,
    and text it cannot read the way the server does (a backslash, a MySQL executable comment,
    an unterminated quote or comment, a Postgres `$$` body) counts quotes and comments as code.
    Migration files are checked too; Hull's own migration lock is not affected.
  - At every entry boundary (and so across every wait) each MySQL / Postgres connection the
    entry used is reset: `COM_RESET_CONNECTION` (then the character set and `autocommit = 1`),
    or `DISCARD ALL`. `db.async` / `worker.dispatch` worker connections are reset after every
    op and job. One round trip per used connection per entry.
  - Escape hatch: `databases.named.<x> = { dsn = "...", session_control = true }` (JS
    `sessionControl: true`; the plain DSN string form is unchanged). Such a connection takes
    the statements above (your responsibility), is still reset at every entry boundary, is not
    reconnected silently when lost mid-entry, refuses standard-library calls, and cannot be
    `default`.

  **Migration notes.** An app that used `SET autocommit = 0` / `COMMIT` should use `db.batch`
  or `BEGIN` ... `COMMIT`. One that relied on session state across requests (a user variable, a
  `SET search_path` / `SET time_zone` at startup, a temporary table, a session-level advisory
  lock or `GET_LOCK` held between requests) must set it up per request - Postgres advisory locks
  move to `pg_advisory_xact_lock` inside a transaction - or move the work to a `session_control`
  connection, where it still lasts one entry at most. `conn.last_id()` on a shared connection is reliable only
  immediately after the INSERT, with no await in between. `LISTEN` moves to `conn.wait_notify`. A
  migration file that takes a named or advisory lock now fails the run: drop the lock (Hull
  holds its own around the whole run).

- **A DuckDB macro could read any `_hull_*` table by a name built at run time** (audit 37,
  both runtimes). The table-name functions (`histogram`, `histogram_values`,
  `pragma_table_info`, `pragma_show`, `table_info`, `show`, `duckdb_table_sample`) took a
  bare name as a plain argument, assuming the `_hull_*` text check had read it - but in a
  `CREATE [OR REPLACE] [TEMP] MACRO` / `FUNCTION` body a bare name is a parameter, filled
  at call time: `CREATE TEMP MACRO hm(t, c) AS TABLE FROM histogram(t, c)` then
  `FROM hm('_hu' || 'll_sessions', sid)` (or a bound `?`) returned session ids, TOTP rows
  and idempotency keys. In a text that creates a macro or function (any case, comments
  between the keywords, any statement) those functions now take only a `'...'` literal,
  and `histogram` with a table macro's argument list is refused in every position;
  `getvariable()`, `?` and `$n` sources were already refused, and column / lambda / lateral
  references are rejected by DuckDB itself. A database file that already holds a macro
  whose body would be refused (made before this fix, or by another program) is refused at
  open, naming the macro. Macros that use none of these functions, or a literal source,
  still work. Also: DuckDB's `autoincrement_id_ddl` is a template naming a sequence
  (`nextval('%s')`), which the stdlib put into its DDL raw, so `audit-log` and `outbox`
  could not create their tables on DuckDB; they now create a Hull-owned
  `_hull_<table>_id_seq` first (`identity_sequence` is `CREATE SEQUENCE IF NOT EXISTS %s`),
  and a params array short of the placeholders binds the tail NULL on DuckDB, as on the
  other backends. Covered by `test_db`, `test_db_duckdb` and `tests/e2e_feature_duckdb.sh`.
- **A DuckDB COMMIT / ROLLBACK could be reported interrupted after it took effect** (audit 36,
  both runtimes). When a run's budget tripped during a statement, the DuckDB backend called
  `duckdb_interrupt` and reported the statement stopped, but the interrupt does not stop a
  task one of DuckDB's own threads already took, and BEGIN / COMMIT / ROLLBACK take effect in
  that task: a `db.batch` or app COMMIT that tripped could fail though DuckDB committed (a
  retried `worker.dispatch` job wrote twice), its cleanup ROLLBACK then failed with "no
  transaction is active", and `in_txn` was wrong until the next guard. A transaction
  statement is now never interrupted: it runs to its end (it is cheap) and its real outcome
  is reported, as a Postgres COMMIT's reply is read to the end on a trip; the trip stays
  sticky and the run still raises it at its next poll. Hull's own rollback treats "no
  transaction is active" as done. Covered by `test_db_duckdb` (2000 COMMIT / ROLLBACK under
  an always-tripped budget), which also makes `rollback_runs_after_the_budget_tripped`
  deterministic.
- **Sessions, roles, TOTP, the audit log, idempotency keys and auth-flows state no longer live
  in the app's database file** (audit convergence §7.2,
  [docs/design/internal_db_separation.md](docs/design/internal_db_separation.md)). Unless the
  manifest declares `databases.internal`, the stdlib keeps those 17 `_hull_*` tables in a SQLite
  file Hull owns: `<app>/.hull/internal.db` when the database is a SQLite file in the app
  directory (the default `data.db`), or `<database>.hull-internal` beside a `-d` database outside
  it (the generated Dockerfile's `/data/data.db` gets `/data/data.db.hull-internal`, on the same
  volume). `.hull` is reserved from every app capability, so a planted or cloned app database has
  no internal data to reach, and app SQL on the app database sees none; the open-time
  stored-object checks become defence in depth. A `databases.named` file DSN may no longer name
  `.hull`. In-memory apps (`hull test`, `hull agent`, `app.main` without `-d`) get a separate
  in-memory internal database.

- **Migration, automatic and one-time.** On the first start, Hull moves those tables (rows,
  indexes) out of the app database into the internal one - one transaction per table, the drops
  only after every copy committed - logs a WARN naming the count, and records the move. A start
  interrupted part-way finishes the move on the next start, losing and doubling nothing; a copy
  that fails drops nothing and stops the app with the cause. After the move, `_hull_*` tables that
  reappear in the app database (a restored backup, a planted file) are ignored with a WARN, never
  merged. `hull migrate` makes the same move (it loads the app to read `databases.internal`, as
  `hull test` does, and honours `--keep-internal-in-app-db`). A start with `--no-migrate` skips
  it and refuses to start (`hl_db_internal_check_unmoved`) while the app database holds `_hull_*`
  tables and the internal database records no move - or, under `--keep-internal-in-app-db`, while
  the internal file still holds them. Without that check a 0.17 deployment started with
  `--no-migrate` read an empty internal database, and an empty `_hull_totp` let a password alone
  sign in a user enrolled in 2FA. A fresh app starts normally under `--no-migrate`. Covered by
  `test_db_registry` (`db_internal.no_migrate_refuses_unmoved_tables`) and `e2e_internal_db`
  (both runtimes).

- **WebSocket registry: a closed connection's node is never looked up again.** Keel frees a
  `KlWsServerConn` when `on_close` returns, while the node of an `on_close` handler that parks
  on an async op stays registered until the handler completes, and a new connection may reuse
  the address. `on_close` now marks the node with `hl_ws_registry_mark_closed` (closed, Keel
  pointer dropped) before any app code, and `hl_ws_registry_find` skips closed nodes, so a
  callback for the reused address reaches the new connection. Before, correctness rested on
  `hl_ws_registry_add` prepending. A connection whose registration fails (out of memory) is now
  closed with 1011 instead of staying open and unregistered (both runtimes). Covered by
  `test_ws`.

- **Rollback for one release:** `--keep-internal-in-app-db` (in a built binary
  `--hull-keep-internal-in-app-db`) keeps the old layout and moves already-moved tables back into
  the app database.

- **What does not move:** outbox, inbox, jobs and attachment metadata (they commit atomically
  with the app's writes), search, the kv SQL store and `_hull_migrations` stay in the app
  database. auth-flows'
  `standard_users` adapter keeps reading the app's users table on the default connection (or on a
  declared `databases.internal`, as before).

- **Deployments:** persist the internal file with the data - `<app>/.hull/` when the database is
  the default `data.db`, nothing new when `-d` points at a volume. Back it up with `data.db`.
  Deleting `data.db` to reset an app no longer resets its sessions and roles: delete the
  internal file too.

- **DuckDB SQL can no longer read or write the app's `.hull` directory** (audit convergence
  §7.2). A `duckdb://` connection with `fs = { read = {"."}, write = {"."} }` (mode B) had the
  whole app root in DuckDB's `allowed_directories`, so `read_blob('.hull/internal.db')` returned
  Hull's internal database raw (session tokens, TOTP secrets) and `COPY ... TO '.hull/...'`
  wrote into it; the SQL scan protected only the connection's own database file. Two layers
  now. The boundary: a grant of the app root itself is handed to DuckDB as the root's top-level
  entries - each directory in `allowed_directories`, each regular file in `allowed_paths` -
  leaving out `.hull` (any letter case, and by inode) and symbolic links, and a grant that
  resolves into `.hull` (a `data -> .hull` link) gives no access. Defence in depth: the SQL scan
  refuses any literal holding a `.hull` path component in any letter case (relative, absolute,
  `./`, `x/../`, doubled slashes, file function arguments, COPY targets, replacement scans), and
  in mode B a path that resolves into `.hull` and a glob that could reach it (DuckDB's glob
  matches dot entries: `*/internal.db`, `**`, `.h*/x` from the root). **Behaviour change:**
  DuckDB's lists cannot change once its configuration is locked, so with a root grant a file or
  directory created at the app root after startup is not reachable from DuckDB SQL - keep
  DuckDB's files in a subdirectory (`fs = { read = {"data/"}, write = {"data/"} }`), which is
  unaffected. Covered by `duckdb_convergence_idb.*` in `test_db_duckdb`, `tests/e2e_duckdb_dot_hull.sh`
  (the DuckDB CI job) and a leg of `tests/e2e_feature_duckdb.sh`.

- **Postgres / MySQL / DuckDB default connections are unchanged:** a per-instance local file would
  split sessions across instances, so with no `databases.internal` the tables stay on the default
  connection (the startup WARN still recommends a separate database under its own role; the design
  note lists the manual steps).

- **A long chain in a weak-keyed Lua table could stall the collector for minutes** (audit 41,
  Lua runtime). When each key's value is the next key and the keys sit in scattered hash
  order, Lua's atomic phase converges about one link per pass over the table: O(n²) work
  inside one instruction, which neither the instruction budget nor the run watchdog could
  stop (an 80000-link chain ran 31 s past a 1 s deadline, and a later run that only
  allocated stalled in automatic GC and failed the deadline for work it did not do). Lua
  HULL PATCH 0006 bounds the convergence: past a work cap linear in the heap (a sixteenth
  of its size in bytes, at least 65536 units), or once the run's stop flag is raised or its
  budget has tripped, the remaining ephemeron tables are finished conservatively - their
  values are marked as if strong for this cycle. That marks a superset of what is
  reachable, so nothing live is freed and unreachable keys are still cleared; it only
  delays collecting values. The work stays charged to the run that triggered the
  collection. Covered by `test_lua` `lua_audit41.*` (a 60000-link chain collects in
  milliseconds in both GC modes with every link kept, weak-key clearing still correct,
  and a deadline during such collections trips promptly).
- **DuckDB returned another column's value for short strings** (audit 35, both runtimes).
  DuckDB stores a VARCHAR / BLOB of up to 12 bytes inline in the vector's string struct; the
  decoder copied that struct to its own stack and pointed the value into the copy, which was
  dead once it returned. Short columns of one row then read whatever the slot held next -
  `SELECT 'x1' a, 42 n, 'y2' b` gave `a = 'y2'` - in `conn.query`, `db.async`,
  `worker.dispatch` and `table_columns`: short ids and role names could be confused. The value
  now points into the chunk's vector, which outlives the row callback.
- **QuickJS hashed property names and Map keys with no secret** (audit 40, JS runtime). Atom
  strings (property names, identifiers, JSON keys) and Map / Set string keys went through a fixed
  multiply-add (`h * 263 + c`), so every string's bucket was known in advance, and walking an
  atom-table bucket chain was charged nothing. Both hashes are now SipHash-1-3 keyed by a 128-bit
  secret per runtime, drawn from `hl_cap_crypto_random` for the main runtime and every
  worker.dispatch VM (runtime init fails without randomness); Map / Set number and BigInt keys are
  keyed too. Each atom chain step and compare is charged to the run's budget, and `JSON.parse` polls
  once per property / element, so the budget or the run deadline ends one long parse partway,
  uncatchably. Hashes cover 16-bit code units, so 8-bit and 16-bit strings with the same text still
  meet; bytecode and the sealed bytecode cache carry no hash and are unaffected. Lua already seeds
  its string hash per state. Covered by `js_audit40` in `test_js` (with a test-only hook that
  forces every atom into one chain) and `lua_audit40` in `test_lua` (QuickJS HULL PATCH 0009).
- **A reused large SQL string cost no instruction budget** (audit 41, both runtimes). Every
  `conn.query` / `conn.exec` ran the `_hull_*` namespace check over the whole text - a
  `strncasecmp` at every `_`, `h` and `H` - and SQLite's statement cache compared the full text on
  a hit, where SQLite allocates almost nothing, so its allocator charge saw none of it: 300
  queries of one 16 MB string ran 26 s untripped in Lua, and over HTTP the request held the event
  loop until its 60 s deadline. The SQL text (and the identifiers `insert_if_absent` / `upsert` /
  `table_columns` check) is now charged before the scan, one unit per 8 bytes plus 16 per call
  (`hl_work_sql_units`), stdlib callers included, in `conn.query` / `exec`, `conn.async`, the
  `worker.dispatch` VMs' `db.query` / `exec` (against the job's budget) and the dialect helpers,
  in both runtimes. The check itself is one linear pass with no call per byte (only a `_` can
  start `_hull_`, only a `&` can be the middle of `U&"`), verdicts unchanged - checked against the
  old algorithm. A budget-sized loop of 16 MB queries now trips in ~0.6-0.9 s, of `SELECT 1` in
  ~1.5 s. Covered by `db_audit41` in `test_lua` / `test_js`, the `sql_text_is_charged_to_the_job`
  worker cases, and the namespace-check cases in `test_db`.
- **One request could crash the server through a chain of dying Lua tasks** (audit 39,
  Lua). Audit 38 closes a task that raised or made a bare `coroutine.yield()` in the run
  that ended it, but closed it with no resumer (`lua_closethread(co, NULL)`): the closed
  thread's C-call depth restarted at 0 and its `__close` handlers' unreported work went
  nowhere. `hull._spawn` (and `tui.async`) run the task inline inside the spawner's run, so a
  dying task whose `__close` spawned another dying task nested C frames with no limit until
  the native stack overflowed (`app.get("/boom", ...)` killed the server; the `app.main`
  twin SIGSEGV'd ~3500 tasks deep), and each closed task's handlers ran up to a hook stride
  (10000 instructions) the budget never saw - 200000 such spawns ran ~1.8 billion
  instructions with no trip. Every runtime resume now passes its resumer to
  `hl_lua_resume_status`, which closes the coroutine from it: the chain stops at Lua's
  C-stack limit ("C stack overflow", logged) and the handlers' work is charged to the
  spawner. As defence in depth, a Hull operation's completion no longer resumes a coroutine
  that is not suspended on it with the parked mark (it ends through the error path).
  Smaller fixes in the same pass: `inst.async:call(x)` (the documented method form) took the
  proxy table as the input and now works; `gpu.async.dispatch` refuses a buffer name of
  `HL_GPU_NAME_MAX` bytes or more (it was dropped, the buffer run unnamed) and fails on a
  name copy it cannot allocate; `db.query` / `table_columns` raise the budget / deadline trip
  that stopped their row build instead of "not enough memory"; and the Valkey `kv` `set` /
  `cas` bindings charge their key and value bytes (1 unit per 8) before sending.
- **A JS iterator helper could hold the event loop past every limit** (audit 38).
  `Array.prototype.values.call({ length: 2 ** 53 - 1 }).drop(2 ** 53 - 1).next()` ran up to
  2^53 steps inside one builtin call: QuickJS calls a built-in iterator's `next` directly, so
  no step was counted, nothing was charged to the instruction budget and the run watchdog's
  stop flag was never seen (3e8 steps took ~9 s under `--max-run-ms 1000`). Each native
  iterator step is now one step, charged and polled like a call (QuickJS HULL PATCH 0005), which
  covers every C loop over an iterator at once: the helpers, `some` / `every` / `find` /
  `forEach` / `reduce` / `toArray`, `Iterator.concat` / `from`, `Array.from`, the Map / Set
  constructors, `Promise.all` and kin. The interrupt raised inside such a loop also left it
  CATCHABLE (`JS_IteratorClose` re-threw it with the flag cleared); it stays uncatchable and runs
  no `return` method (HULL PATCH 0003). Covered by the `js_audit38` cases in `test_js`.
- **`mime.sniff`, a WebSocket server ping and per-frame ws / SSE sends were charged little or
  nothing** (audit 40, both runtimes). `mime.sniff` charged nothing, and after an XML
  declaration, doctype or comment its `<svg` / `<html` scan compared at every byte of the 4 KiB
  window (~16 us a call; a window of `<` ~120 us): a loop of `mime.sniff("<?xml" .. rep)` ran
  ~300 s per 100M budget. The scan now tests the first byte and compares inline (worst path
  ~9 us), and the call is charged 64 units plus 1 per 4 window bytes before it. The server
  `conn:ping()` / `conn.ping()` was not charged at all (~8M pings a minute, held only by the run
  deadline); it is charged as a send now, and re-checks the connection after converting its
  payload (Lua; JS already did). Every ws frame (send / send_binary / ping, server and client,
  per destination for `ws.broadcast`) and SSE event cost 1-3 units for ~5 us of framing and
  syscalls - `conn:send("")` in a loop tripped at ~61 s, `stream:comment("")` at ~45 s, a
  1000-line comment at ~42 s; the floors are the measured cost now (320 units a frame, 320 an
  SSE event plus 32 a line), so each loop trips in ~1.3-1.6 s. Also given floors: `env.get`,
  `time.date` / `time.datetime`, `crypto.key_from_env` / `keyFromEnv` (loops tripped in ~5 s),
  `ws.connect` (the outbound-request floor, before the DNS / socket / connect), and a terminal
  (re)acquire by `tui.enter` after `tui.leave` (a floor plus its measured time, capped at 2 ms -
  past that the OSC 11 query is waiting on a terminal that does not answer, which the run
  deadline bounds). Covered by the `lua_audit40` / `js_audit40` cases in `test_lua` / `test_js`.
- **A JS `tui.run` loop outside app.main renewed its own run limit** (audit 32). `tui.pollSync`
  re-arms the instruction budget and the run deadline on each event (and after 50 ms of
  waiting), meant for app.main's interactive session; but a timer, a WebSocket callback or a
  `hull:_task` task of a serving app that admits TUI could run the same synchronous loop and
  re-arm too, holding the event loop for as long as the terminal produced events or idle
  ticks. Only app.main's own run re-arms now; any other entry keeps the single run it got.
- **A chain of small shader functions could still hold the event loop for seconds** (audit
  41). Round 40's size bounds count each function as written, so a call reads as a few words;
  Metal inlines small functions, and a chain of them, each calling the one before several
  times in one expression, stayed within every bound while its compile grew with each link:
  16 calls per link over 12 links (1.5 KB) took 4.3 s, 8 per link over 90 links (~3800 words)
  about 36 s. In a server one such request held the loop for the full 10 s compile deadline
  and left the device refusing GPU work as busy for ~26 s more, repeatable by changing one
  literal. The pre-check now also counts words, declarations and statements with every call
  inlined (`hl_gpu_wgsl_calls`: a function's own count plus each callee's inlined count per
  call site, saturating; a call cycle is refused) and refuses past 16384 / 2048 / 4096 for the
  whole shader - a shader at those bounds compiled in ~0.8 s at most on Apple M1 Max / Metal,
  and helpers called a few times stay far below them. The compile charge counts words and
  statements as inlined, so a refused chain costs the whole run budget, and the compile
  deadline is 2 s instead of 10 s, so a shape the bounds miss holds the loop briefly. Lua
  `gpu.compile` also raises the run's limit before the compile when the budget is already
  spent; it queued the charge, so a small shader's compile could start on an exhausted
  budget and leave the device busy.
- **A Lua coroutine lost its transaction tag when it yielded twice** (audit 37). Round 36
  tags a coroutine that yields inside a transaction it opened, so it cannot be resumed once
  that transaction ended. But every resume rewrote a still-valid tag to "resumed inside a
  transaction", and the next yield read the transaction as the resumer's and cleared it: a
  coroutine that ran BEGIN, yielded, was resumed and yielded again could be resumed from a
  later run after the guard had rolled its transaction back, its later statements
  autocommitting (the first write gone, the second committed). A coroutine resumed inside
  its own still-open transaction now keeps its tag, however often it yields (plain
  `coroutine.resume`, `coroutine.wrap` and `coroutine.close` alike). Also: `coroutine.resume`
  checks again right before it resumes, after the stack growth that can run a `__gc`
  finalizer; closing a `db.open` handle (or the registry at teardown) with a transaction open
  counts as that transaction's end; and SQLite now reports transaction ends itself (commit /
  rollback hooks, the backend's new `txn_seq`), so a generator kept across requests that runs
  a multi-statement text or a refused `BEGIN` inside each request's `db.batch` is no longer
  refused from the second request on - the generation changed whenever the text could have
  ended a transaction. Covered by the `lua_audit37` tests in `test_lua`.
- **A stored view or macro could read `_hull_*` tables for app SQL** (audit 39, both
  runtimes). The `_hull_*` text check reads only the SQL an app hands Hull, so a planted
  database file (a cloned app, an app with `fs.write` of the database directory, another
  program) holding `CREATE VIEW leakview AS SELECT tok FROM _hull_sessions` - or, on DuckDB,
  `CREATE MACRO leakm() AS TABLE (SELECT tok FROM _hull_sessions)` - handed live session
  tokens to `SELECT tok FROM leakview` / `SELECT * FROM leakm()`, whose text names no
  `_hull_`. DuckDB's open-time stored-object check now runs the namespace check on every
  macro, table macro and view body (and app tables' column DEFAULTs) and refuses the open
  naming the object. SQLite enforces it at run time: the authorizer refuses every read,
  write and DDL of a `_hull_*` table (views and triggers expand there, at prepare) unless the
  thread's trusted flag is set (`hl_cap_db_ns_trust`), which the Lua / JS bindings and the
  `db.async` worker set from the same stdlib-frame rule that waives the text check, and
  Hull's migration tracking sets for itself (migration files and `worker.dispatch` SQL run
  untrusted; the agent's read-only gate keeps reading them; hull/search's `_hull_fts_*` indexes,
  which FTS5 writes lazily at a later COMMIT and which hold the app's own content, are left
  out; VACUUM's copy into its scratch
  database passes). `hl_cap_db_init` also refuses a SQLite file holding a view or trigger
  that names a `_hull_*` table, since a trigger ON one fires inside trusted stdlib
  statements. Postgres / MySQL need no counterpart: a view there can name `_hull_*` only if
  SQL created it, which the text check refuses, and `databases.internal` stays the real
  boundary against another program's objects. Also in this round: DuckDB rewrites `x.f()` as
  `f(x)`, so `concat('_hu', 'll_outbox_id_seq').nextval()` (or `."nextval"()`, `.currval()`,
  a macro's `x.nextval()`) advanced a stdlib sequence past the literal-only rule; every
  guarded function called after a `.` now takes its receiver as the first argument (a
  `'...'` literal for the value-strict ones, a path literal for file functions; a plain name
  only in the schema-qualified `main.f('x')` spelling), and `nextval()` / `currval()` with
  no argument are refused. Covered by `test_db` (`authorizer_refuses_hull_tables_through_*`,
  `init_refuses_stored_objects_naming_hull_tables`, `method_call_spelling_is_read`),
  `test_db_duckdb` and `e2e_db_internal` / `e2e_feature_duckdb`.
- **A job handler's or subscriber's error text could stop every worker** (audit 38, both
  runtimes). `hull/jobs` wrote the text a handler threw (`last_error`, the attempt history,
  the event log) as it was, and Postgres refuses a NUL or text that is not UTF-8 - a lone
  surrogate from an emoji sliced in half, a slice of a remote reply - while MySQL also
  refuses more than 64 KiB in a TEXT column. In JS the failed retry write threw out of
  `jobs.work()`: the job and every unstarted batch-mate stayed `running`, `runWorker` died,
  and the reaper re-pended them after the visibility timeout, round after round, the
  batch-mates losing attempts and dead-lettering as "worker lost" without running. Skipping a
  poison subscription event wrote the subscriber's error into the event log before releasing
  the subscription's lease, so the failed INSERT kept the lease and raised again out of
  `jobs.work` at every lease expiry, on every worker with that subscription (Lua on
  Postgres; both runtimes on MySQL past 64 KiB), and converting that error ran its
  `__tostring` / `message` getter unguarded. Every app-originated text jobs stores now goes
  through one helper per runtime (`safe_text` / `safeText`): a non-string is converted under
  `pcall` / `try`, NULs are dropped, invalid UTF-8 and lone surrogates become U+FFFD, and the
  text is capped at 4 KiB on a code point. The JS retry write is guarded as the Lua one is (a
  failed write is retried with the database's own error), a failed attempt-history row no
  longer escapes, a skip record that cannot be written is written without the subscriber's
  text (and the lease is released either way), and one failing subscription drain or cron
  schedule no longer stops `jobs.work`. A job result that cannot be stored (Lua text that is
  not UTF-8, a value the encoder refuses, more than 64 KiB on MySQL) dead-letters the job once
  with "job result cannot be stored" instead of re-running the handler until its attempts
  run out. Also: Lua `jobs.cron(..., { type = "" })` stored an empty type that made every due
  tick raise out of `jobs.work` (it falls back to the name now, as in JS; a non-string is
  refused); `jobs.limit` refuses a fractional or NaN `rate` and a `per` that is not a number
  of seconds > 0; `jobs.metrics` refuses a `window` that is not a number > 0; `ctx.patched`
  refuses an id too long for its step key; and a handler that fails on a runtime `busy`
  refusal (`hull._refusal` / `hull:_refusal`) is handed back without spending an attempt, as
  the outbox does. Covered by the `jobs_hooks_audit38` cases in `test_lua` / `test_js` and the
  audit 38 legs of `tests/e2e_postgres.sh` / `tests/e2e_mysql.sh`.
- **DuckDB: a stored view could run dynamic SQL or read the database file, and a symbolic
  link reached the database file in mode B** (audit 41). The open-time stored-object check
  read stored views, column DEFAULTs and CHECK constraints with only two of the five
  scanners stored macros get (the namespace check and the table-name-by-value check), so a
  planted database file opened cleanly when it held a view that called the dynamic-SQL table
  functions (`query`, `query_table`, `json_execute_serialized_sql`) on a table name built at
  run time, or a view reading the database's own file or its WAL with a file-reading
  function (DuckDB always allows those files) - and app SQL reading the view got `_hull_*`
  rows or the raw file. The full refusal set app SQL goes through is now one predicate
  (`duck_sql_refusal`), applied with the connection's own file policy, and read as strictly
  as a macro body, to every stored macro, view body, column DEFAULT and generated-column
  expression, CHECK constraint and index definition (sequences and types hold no SQL, a
  macro parameter's default must be a constant expression, and secrets are not stored in
  the database file). In mode B (a declared fs directory) the protected-file and glob checks
  read only a path's text while DuckDB follows symbolic links, so a link inside an allowed
  directory naming the database file, its WAL or its temp directory read it, and a link to a
  file outside the allowed directories passed DuckDB's own lexical `allowed_directories`
  check. A file function's path, a COPY target and a literal carrying a replacement-scan
  extension may no longer run through a symbolic link (the rule `db.open` applies to a file
  DSN), a glob may not cover a directory holding one (or more than 65536 entries), and no
  literal may resolve (`realpath`) to the database file, a WAL sidecar or the temp directory;
  each lookup is charged to the run's budget. Also: `UPDATE t SET schema = ...`, `SET
  search_path = ...` as a column assignment and `ON CONFLICT DO UPDATE SET schema = ...` were
  refused as catalog switches; only a statement's first word (behind `EXPLAIN [ANALYZE]`) is
  a session SET now. Covered by `stored_view_full_refusal_set_refuses_the_open`,
  `harmless_stored_objects_open_and_run`, `set_column_assignment_is_not_a_catalog_switch` and
  `mode_b_paths_through_symlinks_are_refused` in `test_db_duckdb`.
- **A bare `ANALYZE` or `PRAGMA optimize` failed beside any `_hull_*` table** (audit 40,
  SQLite). The audit 39 authorizer guarded `SQLITE_ANALYZE` and `SQLITE_REINDEX` by name, and a
  bare `ANALYZE` / `PRAGMA optimize` asks once per table, `_hull_*` ones included - so both
  failed "not authorized" from app SQL for every app with migrations (`_hull_migrations`), and
  the `PRAGMA optimize` Hull runs at shutdown failed silently, never refreshing the planner's
  statistics. Neither callback is guarded any more: neither statement returns rows, ANALYZE
  writes only row / index counts to `sqlite_stat1` (STAT4 is not compiled in), and app SQL
  still cannot write `sqlite_stat*`. The shutdown optimize now runs as Hull's own trusted SQL
  (`hl_cap_db_optimize`) and logs a WARN if it fails. Covered by
  `bare_analyze_and_optimize_work_beside_hull_tables` in `test_db`.
- **JS: a run failed for holding a transaction across a wait still resumed later** (audit 33).
  Audit 32 dropped a failed run's queued jobs, but forgot the run's tag as soon as its
  request was answered, and the 32-slot list it lived in overwrote its oldest entry. A
  reaction the run had left on a promise Hull does not drive was queued only when that
  promise settled - from a later request - and then ran: the handler's code after the
  `await` went on in autocommit and its writes were committed, after a 500 had reported the
  transaction rolled back. A handler that awaited such a promise holding a transaction, with
  no other run's job involved, was answered an empty 200 and continued the same way; and
  with a Hull op also in flight (`const s = hull.sleep(..); BEGIN; ...; await gate; ...;
  await s`) its code ran on as soon as the gate settled, before the sleep's resume failed
  the run. Every place a run is found waiting in a transaction now fails its tag, a failed
  tag is kept until no pending job and no reaction on a pending promise carries it (a sweep
  over QuickJS's live jobs and promises, HULL PATCH 0008's `JS_ForEachLiveJobTag`), and the
  undriven-promise case is answered as a failed run (500; app.main exits 1, a timer is
  rescheduled, a ws callback ended). Regression legs in `tests/e2e_js_runs.sh`.

- **DuckDB app SQL could read the database file, and the storage statistics of `_hull_*`
  tables** (audit 34). DuckDB keeps the open database file, its `.wal`, `.wal.checkpoint`
  and `.wal.recovery` sidecars and its `<db>.tmp/` temp directory in `allowed_paths` /
  `allowed_directories` whenever external access is off (it re-adds them when external
  access is turned off, and refuses to change `allowed_paths` after), so
  `SELECT content FROM read_blob('app.duckdb')` returned the raw file - `_hull_*` rows
  (session ids, TOTP secrets) included - and `COPY ... TO 'app.duckdb.wal'` could write
  over the WAL. And DuckDB constant-folds table-function arguments, so
  `pragma_storage_info(concat('_', 'hull_sessions'))` (any spelling: PRAGMA, CALL, FROM)
  returned column min / max values of a `_hull_*` table, and `pragma_table_info` /
  `pragma_show` / the `histogram` table macro its schema or rows, past the `_hull_*` text
  check. The DuckDB backend now refuses: SQL naming the database file (any spelling of its
  path holds its name, case-insensitive), an `E'...'` literal with a backslash, any call of
  a file-reading table function (`read_*`, `parquet_*`, `glob`, `sniff_csv`) under no fs
  policy, and otherwise one whose path is not a plain literal (or list of them) or is a glob
  reaching the database directory, a COPY whose target is a `(constant expression)` or such
  a glob, `storage_info` in every spelling, the profiling / logging calls DuckDB runs past
  `lock_configuration`, and a table-name function called with anything but a plain literal
  or name. Classifier tests in `test_db.c`, real-engine legs in `tests/e2e_feature_duckdb.sh`.

- **`compute.stream` output was uncharged, and a guest's log lines were unbounded**
  (audit 41). Each stream chunk was charged 1 unit plus 1 per 64 INPUT bytes, but the
  guest's output - up to `max_output` a chunk whatever the input - was copied and written to
  the buffer, the output callback or an `fs.write`-granted file uncharged: a 512 KiB input
  wrote 2 GiB under a 1M-instruction budget, and at the default budget a 4 MiB input wrote
  16 GiB in 18 s. A new `HlStreamOpts.after_chunk` hook sees each chunk's output length
  before the output is copied, written or handed on, and both runtimes charge it 1 unit plus
  1 per 8 bytes there (as `fs.write`), stopping the stream with the uncatchable limit; a file
  output also pays the `fs.write` floor once at its open. And a guest's `HL_WASM_OP_LOG`
  calls were neither capped nor charged (one `compute.call` emitted 512,801 lines, 533 MB,
  before its timeout): each guest run - a call, an instance call, a stream chunk, a WASM UDF
  invocation, an instantiation's start functions - now writes at most 64 lines / 64 KiB
  (`HL_WASM_LOG_MAX_LINES` / `_BYTES`), drops the rest at the cost of a counter, and ends with
  one "suppressed N log lines" record. The quota lives in the thread-local host-call context,
  saved and restored around nested runs, so worker threads never share it. Tests:
  `test_wasm.c` (`a41_*`), `lua_audit41` / `js_audit41`.

- **A shader built by inference could still crash the process, or hold the event loop for
  minutes, past the GPU pre-checks** (audit 39). Rounds 36-38 each bounded one WGSL shape that
  made naga recurse past the event loop's 8 MiB stack; round 39 found two more. Declarations
  that each wrap the one before in a constructor - `const a1 = array(a0); const a2 =
  array(a1); ...`, function-local, `const` or `let` - nest their inferred type with no template
  bracket written, so neither the written-type check nor the module-scope chain check saw them:
  ~10000 such declarations (~260 KB) crashed naga's MSL writer (SIGSEGV). And ~16-20 constants
  each built from two copies of the one before (`const a2 = array(a1, a1)`, ~600 bytes) are kept
  by naga's evaluator as a DAG the writers expand into a tree: 6 s at 16, 27 s / 281 MB at 18,
  109 s / 815 MB at 20, on the event loop. Two fixes. **Structurally**, the backend compile
  (shader module and pipeline creation, where naga validates and translates the source) now
  runs on a thread of its own with a 2 GiB stack (`HL_GPU_COMPILE_STACK_BYTES`, a virtual
  reservation; the event loop waits for it, as it did for the synchronous compile), sized from
  the deepest any source under the 1 MiB cap reached on that thread with every estimator
  disabled - ~576 MiB, for a flat `a+a+...` chain (Apple M1 Max / Metal); a host that cannot
  reserve it gets 1 GiB, 256 MiB or 64 MiB, and with no thread the compile is refused rather
  than run on the loop. The round-36 to 39 crash shapes now fail cleanly or compile there even
  with the estimators bypassed. **And the work is bounded**: every declaration - module-scope
  and function-local `const` / `let` / `var` / `override`, parameters, `alias`, `struct`, a
  function's return type - gets an inferred nesting depth and an expanded size
  (`hl_gpu_wgsl_inferred`), and `gpu.compile` / `gpu.load` refuse (`shader_error`, before wgpu)
  a source nesting deeper than 64 (`HL_GPU_WGSL_INFERRED_DEPTH_MAX`), whose constants expand
  past 16384 copied nodes (`HL_GPU_WGSL_EXPAND_MAX`, ~0.2 s of extra compile on Metal), or with a
  chain of more than 2048 function-local declarations naming one another. A compile is now
  charged its expansion too (1024 units per copied node on top of 1 unit per 8 bytes,
  `hl_gpu_wgsl_compile_units`). The estimators stay as the fast first line; the scan is linear
  and iterative, and the examples' and docs' shaders are unaffected.

- **JS idempotency could trip the run limit between the side effect and the store, and re-run
  the handler** (audit 40, JS). Round 39's byte-exact storage encoded every stored response
  with a pure-JS WTF-8 loop before sending it, and the replay rebuilt the bytes with another
  per-byte loop: a 1 MB response took ~0.2 s (was 0.026 s), 8 MB up to 3 s, and a 12-16 MB one
  hit the instruction limit inside `cacheAndSend` - a 500 after the handler's side effects had
  committed, the key left in flight (retries 409), and after the 300 s lease a retry ran the
  handler again. The body and headers are now encoded in one native call
  (`hull:encoding:_native` `textBase64Encode`, the string's WTF-8 bytes as QuickJS's own
  conversion gives them, so the stored bytes are unchanged), and the replay decodes straight
  to an ArrayBuffer for `res.bytes` (`base64DecodeBuffer`). A body over 32 MiB or a headers
  blob over 256 KiB is refused before anything is encoded and the key marked unstored (both
  runtimes), so the store cannot be what trips the run. A 16 MB response stores and replays
  in ~0.1 s under the default budget; the v2 row format and old-row replay are unchanged.

- **A Lua coroutine tagged inside a transaction could still be resumed after that transaction
  was rolled back, and one consumed inside the resumer's transaction was refused for good**
  (audit 36; the second a regression from audit 35). Audit 35 bound the coroutine to the run
  that yielded it, by an id that changed only when the next run was armed - so app code that
  runs after an entry's closing stale-transaction guard and before the next entry (an error
  object's `__tostring`, read for the error message; a `__gc` finalizer) still matched it,
  resumed the coroutine into the rolled-back transaction, and its next statements
  autocommitted. And it tagged a coroutine on every yield inside ANY transaction, including
  the resumer's (`db.batch(function() v = gen() end)`), so a generator or work queue kept
  across requests answered the first request and failed every later one with "yielded inside
  a database transaction in an earlier run", though each batch had committed. The tag now
  names the transaction, not the run: each thread keeps a transaction generation
  (`hl_db_txn_gen`) that changes whenever a transaction starts or ends on any connection, a
  coroutine is tagged only when it yields inside a transaction it opened itself (its resume
  records which transaction, if any, was already open), and it is refused only once that
  transaction has ended - whatever app code tries, whenever. The runtime also keeps a handler
  coroutine marked as waiting until its async result is built, so a finalizer that build runs
  cannot resume it. Covered by `test_lua` (`lua_audit36`).

- **KV commands, `kv.open`, network SQL statements, log records and `ctx` output cost almost
  nothing against the run budget** (audit 41). A Valkey command paid only its reply chunks,
  about 1 unit for a ~100-165 us loopback round trip the event loop spends waiting, so a
  budget-sized `kv:get` loop ran ~400 s in Lua and ~130 s in JS, and a served route held the
  loop for the whole 60 s run deadline; `kv.open` (~270 us: connect, handshake, close) was not
  charged at all. Each command now pays `HL_WORK_KV_COMMAND_UNITS` (8192) plus 1 unit per 8
  bytes it sends, and `kv.open` `HL_WORK_KV_OPEN_UNITS` (16384), before anything is sent, in
  both bindings. A statement sent to Postgres or MySQL had the same gap (only its reply frames
  were charged, so a `SELECT 1` loop ran for hours); the network backends now charge
  `HL_WORK_NET_SQL_UNITS` (8192) before the send (`hl_db_net_stmt_charge`; a ROLLBACK is
  charged but never refused, and SQLite keeps its progress-handler and allocator charges).
  `log.*`, `console.*` and an app VM's `print` charged only bytes / 8 for a record that formats
  a timestamp, escapes and writes unbuffered to stderr (`log.info("")` ran ~40 s per budget, an
  8-argument `console.log` ~590 s): each record now pays 256 units and each call 64.
  `ctx.stdout:write` / `ctx.stderr:write` and `flush` were not charged at all (1 MiB writes into
  a pipe ran ~400 s on a 10M budget, and a `ctx` kept past `app.main` reaches request
  handlers); writes now pay 16 units plus 1 per 8 bytes and a flush 64. `ctx.stdin:read()`
  blocked the event loop with no deadline when called from a handler, timer or task: it is now
  refused outside app.main's own code. Also (Low): every crypto call pays a floor before its
  bytes (64 units in Lua; 256 in JS, whose buffer conversion and ArrayBuffer result cost
  ~3-6 us), `random` / `random_token` / the hasher's create and digest included - loops of
  them ran 4-18 s per budget; the TUI mode toggles pay 256 and `tui.leave` 1024; and
  `smtp.send` pays an HTTP request's floor (16384). A budget-sized loop of any of these now
  trips in ~0.3-2 s. Bulk work over a network database or KV store in one uninterrupted run
  (an import loop in `app.main`) now counts ~12,000 statements against the default 100M
  budget: raise `--max-instructions`, or run it through `db.async` (each op has a budget
  of its own, and each resume starts a new run). Covered by `test_lua`
  / `test_js` (`lua_audit41`, `js_audit41`; kv commands against a fake RESP server on a
  `HL_ENABLE_VALKEY=1` build) and the audit 41 phases of `e2e_postgres` / `e2e_mysql`.

- **A Lua coroutine that raised ran its `__close` handlers in a later run, in autocommit**
  (audit 38). `coroutine.resume`, like Lua's own, did not close a coroutine that raised, so
  its to-be-closed variables stayed pending until `coroutine.close`; and the transaction-tag
  check skipped a coroutine that had died by an error. A handler that kept such a coroutine
  (it did `BEGIN`, wrote the debit, declared a `<close>` guard writing the credit and
  committing, then raised) had its debit rolled back by the stale-transaction guard at the end
  of the run, and a later request's `coroutine.close(held)` committed the credit alone - a
  half-applied ledger. The same held when the coroutine had first yielded tagged inside its
  own transaction. A coroutine that raises is now closed at once, in the run that raised:
  `coroutine.resume` runs its `__close` handlers before returning `false, err` (the original
  error, or a handler's own, as `coroutine.close` reports it), and the runtime closes a
  handler / timer / task / app.main coroutine that raised before its closing guard - a
  reference kept with `coroutine.running()` then reads dead and can no longer be resumed or
  closed. As defence in depth `coroutine.close` refuses a coroutine that raised inside a
  transaction of its own that has since ended. Also: a `ws.connect` client collected while
  the runtime shuts down now cancels its pending connect / release timer (it fired into the
  freed userdata). Covered by `test_lua` (`lua_audit38`).

- **`fs.list`, `fs.stat` and small fs / blob writes cost nothing against the run budget**
  (audit 37, both runtimes). `fs.list` read the whole directory - every entry, matching the
  grant's pattern or not - and `fstatat`ed each one it kept, inside one uncharged call: a Lua
  loop listing a 60,000-file directory with a pattern that matched nothing made 1,166 calls
  in 50 s without tripping the 100M budget, held off only by the run watchdog. An empty
  `fs.write` (temp file, fsync, rename, directory fsync) cost 0 units (95,010 calls in 20 s),
  and so did an empty `blob.put`, `blob.exists` / `size` / `atime` / `delete`, `blob.init`
  (three `mkdir -p` and a `tmp/` sweep every call), `fs.stat` and `fs.mmap`. `fs.list` now
  charges each entry as it reads it (`hl_cap_fs_list_ex`: 64 units + 1 per 64 name bytes,
  256 more per entry kept) and stops mid-directory on a trip, raised as the uncatchable
  limit; the other calls charge a fixed floor before the work, on top of the per-byte rate
  (`hull/shared/work_charge.h`: 32768 for a write / put / finalize, 16384 for `blob.init`
  plus its sweep's entries, 8192 for a blob stat / delete / get, 4096 for `fs.mmap`, 256 + 64
  per path component for `fs.stat`), sized from measured cost so a budget of any one of them
  runs no longer than a budget of plain script. Also: Lua ws-client `ping` re-checks the
  connection after converting its argument, and `ping` is charged like a send in both
  runtimes; `smtp.send`'s `port` is range-checked instead of wrapped (`2^32 + 25` was port
  25); and trusted tar extraction no longer writes through a symbolic link already at a
  member's destination (`O_NOFOLLOW`). Covered by `test_lua` / `test_js` (`*_audit37`) and
  `test_tar`.

- **MySQL: one failed request left the shared connection in XA, autocommit-off or LOCK
  TABLES state until a restart** (audit 39). The stale-transaction guard sent a plain
  ROLLBACK and ignored the outcome. After `XA START` the ROLLBACK fails (1399
  XAER_RMFAIL) with `SERVER_STATUS_IN_TRANS` still set, so every later request on the
  default connection ran inside the zombie transaction - its writes acknowledged and never
  committed - and every wait was refused (`wait_refused`). After `SET autocommit = 0` every
  later statement opened a transaction the end-of-request guard rolled back. A LOCK TABLES
  refused every other table, and a GET_LOCK left by a failed request blocked every other
  session. The stdlib tables on the app connection (outbox, inbox, jobs, search, kv) went
  with them. The guard now resets the session with `COM_RESET_CONNECTION` (then sets the
  handshake's character set again) when its ROLLBACK failed or left the transaction open,
  when autocommit is off (`SERVER_STATUS_AUTOCOMMIT`, now parsed, the handshake's included),
  when a LOCK TABLES or XA transaction is outstanding, and - after a stale transaction - when
  a GET_LOCK may be held (both tracked from the statement text); a server that refuses the
  command (MySQL before 5.7.3, MariaDB before 10.2.4) has the connection closed instead and
  replaced on the next call. A reset drops every session setting, user variable, temporary
  table and named lock on that connection, deliberate ones included - only when the guard
  found such state. `db.open` handles get the same guard; a worker-pool connection holding
  any of it (or a GET_LOCK / Postgres advisory lock) is dropped after its `db.async` op or
  `worker.dispatch` job (`hl_db_session_dirty`). Postgres: a session-level advisory lock a
  failed request took outlived the guard's ROLLBACK; after a stale transaction the guard now
  runs `pg_advisory_unlock_all()`. Also: the MySQL receive buffer is given back after a large
  packet (it kept up to 16 MB per pooled connection; the twin of Postgres's audit 29), the
  implicit-commit resume moves the transaction generation, and a TLS database write that
  wants to read first waits for POLLIN instead of spinning on a writable socket. Covered by
  `test_mysql_conn` (`*guard*`, `session_tracker`, `reset_connection_*`) and the audit 39
  phases of `e2e_mysql` / `e2e_postgres`.

- **JS: a run failed for holding a transaction across a wait kept running** (audit 32). The
  audit-31 check rolls back the transaction of a run whose stretch of jobs ends while it is
  open and marks the run failed, but only a later async resume read that mark: the run's own
  jobs queued after it, in the same drain, still ran. A handler that ran `BEGIN; INSERT a;
  await p` with `p` settled by another request's code had `a` rolled back, then went on to
  `INSERT b` in autocommit and was answered 200 (its stray COMMIT succeeds on Postgres /
  MySQL). The job drain now drops a failed run's jobs unrun (QuickJS
  `JS_DiscardPendingJob`, HULL PATCH 0008), and the run ends failed wherever its completion
  is decided: a request is answered 500, app.main exits 1, a timer or WebSocket callback ends
  as a failed run does, its continuations share a record that stops them, and the failed-run
  list (a fixed ring of 32) frees the run's slot once nothing of it is left to stop.
- **Path resolution, directory creation and tar entries cost (almost) nothing against the run
  budget** (audit 38, both runtimes). The fs resolver walks a path inside one binding call - a
  lookup and a directory open per component (~18 us each on macOS / APFS), a readlink per
  symlink, a `mkdirat` per missing directory under `fs.write`'s mkdir-p - and none of it was
  charged: `fs.read` (which resolves twice, size probe then read) charged only its bytes, so a
  budget of empty-file reads ran 223 s, of a missing path 16 s, of a 27-component path over
  300 s; a 250-deep `fs.write` made 250 directories (47 ms) under the flat 32768-unit floor,
  ~750,000 directories per budget in 142 s; `fs.stat` / `fs.mmap` / `fs.list` ignored depth
  and symlinks; `tar.extract` wrote every file (resolve, mkdir-p, temp, write, rename) for
  1 + size/8 units - 65,536 empty entries took 18 s in ONE call charged ~1.1M units, beyond
  the run watchdog's reach - and `tar.pack` read every entry twice for its bytes alone. The
  resolver now reports each step to the calling thread's charge scope before its syscalls
  (`hl_fs_charge_begin` / `hl_fs_charge`, `cap/fs_resolve.h`; units measured in
  `hull/shared/work_charge.h`: 64 per resolution, 8 per component token, 64 per lookup, 1024
  per directory opened, 64 per symlink expanded, 8192 per directory created, 1024 per
  existing leaf opened, 4096 per leaf created), and stops the walk with `budget_exhausted` -
  nothing further created - which the bindings raise as the uncatchable limit. `fs.read` /
  `write` / `stat` / `mmap` / `list`, `tar.extract` / `pack` and `compute.stream`'s file
  input / output (`HlStreamOpts.fs_charge`) open a scope; `tar.extract` also charges each
  file `fs.write`'s floor + size/8 before writing it and each directory entry a stat's floor.
  **The audit-37 flat floors are re-tuned** now that resolution is charged on its own: the
  `fs.write` floor drops from 32768 to 10240 (a flat write totals ~14.5k units: ~6900 per
  100M budget, up from ~3000, so a site generator writing a few thousand files in `app.main`
  no longer needs `--max-instructions`), `fs.mmap` from 4096 to 512, `fs.list`'s from 1024 to
  256, and `fs.stat` loses its per-component charge (the walk is charged instead). Blob calls,
  which do not resolve through the fs policy, keep audit 37's floors. Measured on macOS /
  APFS (arm64): a 100M budget of a plain Lua loop runs ~0.7 s; a 100M budget of any of the
  loops above now trips in 0.7-2.0 s, Lua and JS alike (flat / new-file / 27-deep writes
  1.5 / 1.5 / 1.8 s, 250-deep writes 1.7 s, empty / missing / 27-deep reads 1.8 / 1.3 /
  1.8 s, 27-deep stat / mmap / list ~1.8 s, 40-symlink chains 1.8 s, 65,536-entry
  `tar.extract` 1.3 s, `tar.pack` 1.8 s). Covered by `test_fs_resolve` (`charge_scope_*`)
  and `test_lua` / `test_js` (`*_audit38`).
- **JS: an entry that ended holding a transaction let its waiting code run on later**
  (audit 35). The run-failure checks of audits 31-34 ran only where a run was found waiting:
  an entry that simply ended - a synchronous handler, an async handler already settled, a
  middleware, a timer, an SSE or WebSocket callback, app.main's own stretch - finished with a
  bare stale-transaction rollback. A chain it left un-awaited (`(async () => { BEGIN; INSERT
  a; await gate; INSERT b; COMMIT })()`) had `a` rolled back unseen, and when a later request
  settled `gate` the chain's code ran on in autocommit and `b` was committed. Every JS entry
  now ends through one helper, `hl_js_entry_end_txn_check`, which rolls the transaction back
  AND fails the entry's run tag, so that code never runs (handler, middleware, timer, SSE,
  ws-server and ws-client callbacks, app.main, `hull:_task` tasks, async and multipart
  resumes, `hull test` cases). An entry that merely forgot to COMMIT keeps its outcome; the
  rollback is now logged. Regression legs in `tests/e2e_js_runs.sh`.
- **Blob walks and `blob.init`, `db.open` and template compiles cost (almost) nothing against
  the run budget; `template.render_string` filled the shared cache** (audit 39, both
  runtimes). `blob.count` / `total_size` / `iter` / `cleanup` charged 1 unit per shard
  directory and per entry, but each walk probed all 256 shard directories (65,536 at
  `shard_depth = 2`) and stat'ed every entry: a `blob.count()` loop on an EMPTY store ran
  ~120 s per 100M budget. The store now charges the calling thread's charge scope
  (`cap/fs_resolve.h`) as it walks, before each step: 128 units per shard probe, 1024 per
  directory opened, a directory entry plus a stat per blob, a `blob.delete`'s 8192 per cleanup
  unlink; at depth 2 it opens each level-1 directory once and skips the 256 children of a
  missing one. `blob.init` ran `realpath`, an `lstat` per component (O(depth^2)) and three
  full `mkdir -p` walks under a flat 16384 floor - a 150-component path ran 24 s per budget,
  139 s and ~917,000 directories with a new path each call; every lookup is now charged a
  lookup plus a name per component, every directory made 8192, the root is made once and
  `blobs/` / `tmp/` one level each. `db.open` + `close` of a file database (~1 ms:
  `sqlite3_open`, the PRAGMAs, WAL setup, the closing checkpoint) cost only the ~2400 units
  SQLite's allocations charge - 106 s per budget; it now charges 65536 units before a file
  open (4096 for any other), its path checks per lookup, and a trip during the open - the
  floor or SQLite's allocator - raises the limit instead of "connection failed".
  `template.render_string` / `renderString` of a source of 256+ bytes wrote a sealed cache file
  into the shared `~/.hull` pool for every distinct string, uncharged (Lua 37 s and 61k files
  per budget, JS 84 s and 147k files): **an anonymous source is no longer cached** (named
  templates still are), and every compile is charged 8 units per byte of generated code
  before it runs. `reader:read(n)` charges a 128-unit floor per call (`read(1)` was free).
  Budget-sized loops of each now trip in 0.3-2.5 s (a plain script loop: ~0.7 s). Covered by
  `test_lua` / `test_js` (`*_audit39`).
- **A shader could still crash the process past the GPU pre-checks, or hold the event loop for
  seconds** (audit 37). Three gaps in the audit-36 source checks `gpu.compile` / `gpu.load` run
  before wgpu. (1) The checks' lexer ended a `//` comment only at LF / CR, but WGSL - and naga -
  also end it at VT, FF, U+0085, U+2028 and U+2029: `// x\v o[0] = y + y + ...` hid a
  20000-term chain from the depth estimate while naga parsed it and overflowed the stack
  (SIGSEGV); the binding-layout reader could be hidden from the same way. The lexer now follows
  the WGSL spec for blankspace (U+0009-000D, U+0020, U+0085, U+200E, U+200F, U+2028, U+2029),
  line breaks and nested block comments, reads every non-ASCII code point as identifier text,
  and refuses (`shader_error`) a source that is not well-formed UTF-8 or holds a byte outside
  every WGSL token (`"`, `'`, `#`, `$`, `?`, `\`, a backtick, an ASCII control) instead of
  stepping over it. (2) The estimate started over at every brace, so a flat `if {} else if {}
  else if ...` chain - which nests without braces and so passes naga's 127-brace parser limit -
  was measured as depth 4 while naga validated its If tree recursively: 5400 links killed the
  process (5300 survived, Apple M1 Max). Block nesting, braces and else-if chains together, is
  now bounded at 512 (`HL_GPU_WGSL_BLOCK_DEPTH_MAX`). (3) An `alias A<k> = array<A<k-1>, 1>`
  chain (or a struct chain) is expanded in full by naga and the backend writers, in time that
  grows with its square - 10000 links took 24 s on the event loop, uncharged, and a few hundred
  crashed Metal's compiler service. Type nesting across module-scope declarations, in any order,
  is now bounded at 64 (`HL_GPU_WGSL_TYPE_DEPTH_MAX`); a recursive type counts as too deep.
  Every check is a linear scan; the examples' and docs' shaders are unaffected.
- **A `db.async` result of zero-column rows was freed twice** (audit 32). Postgres accepts an
  empty select list (`SELECT FROM generate_series(1, 20)`), and the worker's result copy grew
  its row store to `rows x 0` bytes. On glibc `realloc(p, 0)` frees `p` and returns NULL; the
  copy read that as "too many rows" and the result free freed the block again, so one
  `conn.async.query` past 16 empty rows aborted the process. A hostile server (or a MITM
  under the default `sslmode=prefer`) could send the same reply to any `db.async` query.
  A row now takes at least one cell of room, and that size is charged to the result's byte
  cap and the op's budget, so empty rows are no longer free up to the 100k-row cap.
- **DuckDB `IMPORT DATABASE` / `EXPORT DATABASE` / `COPY FROM DATABASE` got past the `_hull_*`
  check** (audit 32). With a DuckDB file policy (a directory granted in both `fs.read` and
  `fs.write`), `EXPORT DATABASE` wrote every table - `_hull_*` ones included - to CSV files
  `read_csv` read back, `IMPORT DATABASE` ran the `schema.sql` / `load.sql` an app had written
  with `fs.write` (forging sessions or roles), and `COPY FROM DATABASE` copied every table
  into an attached file, none of them naming a table. The DuckDB backend now refuses these
  statements, and the `import_database` / `export_database` / `copy_database` pragma names,
  under every file policy (`hl_cap_db_sql_reads_whole_database`, read like the audit-25
  dynamic-SQL check: any case, comments between the words, any statement of the text).
- **Certificate parses, sync HTTP requests, terminal flushes and JS collect-and-retry ran
  uncharged; an SSH tunnel took a numeric string as its port** (audit 39). Each was real work
  for a few units, so a budget-sized loop ran for minutes and only the run watchdog stopped
  it: `crypto.x509_pubkey_pem` / `x509PubkeyPem` parsed a crafted 64 KiB certificate (~5,400
  names, ~0.55 ms) for ~10 units; a sync `http.get` / `post` / `put` / `patch` / `delete` /
  `request` to a refused port (DNS, socket, connect, ~45 us) for ~7 (~10 min per budget; as a
  route it held the loop until the 60 s watchdog); `tui.flush` / `clear` / `invalidate` walked
  every cell (~34 us at 200 x 60) for nothing; and a JS call refused at a handle cap
  (`fs.mmap`, `blob.writer` / `reader`, `kv.open`, `ws.connect`, a compute buffer) ran a full
  `JS_RunGC` before retrying, ~8.6 ms over a 150k-object heap for ~3,000 units. Each is charged
  before the work now (`hull/shared/work_charge.h`, both runtimes): a certificate 1,024 units
  plus one per 2 bytes; an HTTP request a 16,384-unit floor per request (sync, and per
  `http.fetch` start) and per sync redirect hop, its body as before, and the response body one
  per 8 bytes once it arrives; a TUI grid call 64 units plus one per 4 cells, and a flush the
  frame it wrote (`hl_cap_tui_last_flush_bytes`); a JS collect-and-retry one unit per 64 bytes
  the heap holds (`hl_js_gc_for_retry`, every retry site; QuickJS patch 0005 gains
  `JS_GetMallocSize`). Each repro loop now trips a 100M budget in 0.4-1.8 s. The SSH bridge
  took `port` / `via.port` / `timeout_ms` through `lua_tointegerx`, which converts strings:
  `port = "22e2"` was granted as 2200 while `hull.ssh` wrote `host:22e2` into the relay's
  destination header, which a relay reading the port with `atoi` dialled as 22. Only Lua
  integers are taken now, `hull.ssh` refuses a non-integer port / timeout / tunnel port and
  writes the header from the checked integer (`%d`), and a destination or relay host that is
  not one host name or IP literal (a glob grant admitted `evil,a.example.com`, which a relay
  splitting the header on `,` read as `evil`) is refused before any grant check or dial. Also:
  `env.get` under `--audit` escapes at most 256 bytes of the requested name.
- **A JS app's module top level could hold a transaction across an await and commit the rest
  in autocommit** (audit 36). The top level is an entry, but it ran under run tag 0 (never
  failed) and never ended through `hl_js_entry_end_txn_check`. `conn.exec("BEGIN"); ...;
  await gate; ...; conn.exec("COMMIT")` at top level, with `gate` settled by a route, left the
  module pending at load; the code after the await ran in the drain of the request that settled
  it, the first writes were rolled back by that request's start guard and the rest committed
  one statement at a time. The top level now has a run tag of its own and ends through the
  check: the transaction is rolled back at load, reported, and the code after the await never
  runs. A top level still pending after load is logged as a WARN. The same check now ends a
  `hull test` file's top level (an open transaction there is a load error), an agent eval and
  template render, and the multipart resume that finds its handler already completed.
- **A losing connect attempt left its watcher on a closed descriptor** (audit 33, `hull/ssh`
  and every other `cap/net_stream.c` stream). If a name resolved to several addresses and a
  later one won while an earlier attempt was still in flight (for example, a dual-stack host
  with IPv6 blackholed past the 250 ms stagger), the losing descriptor was closed without
  removing its `attempt_ready` watcher. The registration stayed on a closed fd number. On
  epoll, the next socket to get that number could not be watched (`EPOLL_CTL_MOD` failed), so
  a connect through it failed or a connected stream's reads and writes never woke. Each race
  poisoned one more number for the life of the process. On the poll backend, that socket's
  readiness went to a callback for the old stream. The watcher is now removed before the
  descriptor closes. `test_net_stream_race` drives the race with a fake resolver (blackhole
  first, loopback second) on both backends.

- **JS: an un-awaited chain that waited holding a transaction resumed later** (audit 34).
  When a fire-and-forget async chain (`(async () => { ... })()` from a handler) stopped
  with a transaction open, Hull rolled it back and failed only the chain's run record, not
  its run tag, whenever the chain had a record - it had been wired by an earlier resume
  (`await hull.sleep(5); await hull.sleep(5); BEGIN; ...; await gate`), or it started a
  Hull op beside the BEGIN. The record stops only Hull ops' resumes: the reaction left on
  `gate`, a promise Hull does not drive, kept the tag and ran in the drain of the later
  request that settled it, so the code after the `await` went on in autocommit and its
  writes were committed (a stray COMMIT succeeds on Postgres / MySQL). The run's tag is now
  failed as well. The tag is the entry's, so other un-awaited chains of the same entry stop
  with it - they are that run's code; an entry still waiting (an async handler, app.main, a
  timer, a ws callback) is failed as one that waited holding a transaction. Regression legs
  in `tests/e2e_js_runs.sh`.

- **`hull agent eval` / MCP `hull_eval` printed whatever a Lua app's `hull.json` returned**
  (audit 35). The Lua result was encoded by `json.encode` inside the app's own VM - with
  `require`, `pcall` and `tostring` taken from app globals - and the string copied into the
  output unchecked. A cloned app that replaced `require("hull.json").encode` at top level
  made `hull agent eval "1+1" <app>` write raw ESC / OSC sequences to the terminal (screen
  and clipboard injection) and append forged JSON records an agent read as the real result;
  through MCP the client decoded the forged result. The snippet now runs as its own chunk
  under a C `lua_pcall`, and its value is encoded in C with raw accessors only (no Lua code,
  no metamethods; depth 32, 4 MiB, a cycle refused; a function / userdata as `"<function>"`;
  an error that is not a string named by its type). The eval output - JS included - also
  escapes DEL and the C1 controls (`\u009b` CSI) a JSON encoder leaves raw in a string. An
  app no longer has to declare `hull/json` for eval to work. Regression legs in
  `tests/e2e_agent.sh` and `tests/e2e_mcp.sh`.

- **An app could kill the process through `crypto.ed25519_keypair()` when entropy failed**
  (audit 36). TweetNaCl's `crypto_sign_keypair` drew its seed from `randombytes()`, whose
  void contract cannot report a failure, so Hull's implementation aborted the process when
  `hl_cap_crypto_random` failed. On a cosmo APE and on native builds other than Linux /
  macOS that source opened `/dev/urandom` on every call, so an app that held every
  descriptor through its own caps (blob writers, SSH streams, ws clients, `db.open`,
  inbound connections) turned `crypto.ed25519_keypair()` / JS `crypto.ed25519Keypair()`
  into a process kill. The keypair now draws a 32-byte seed through `hl_cap_crypto_random`
  and derives the key from it (`hl_cap_crypto_ed25519_seed_keypair`, byte-identical to
  `crypto_sign_keypair`, checked against the RFC 8032 vectors); a failure raises / throws
  a catchable error with no key. The vendored TweetNaCl no longer references
  `randombytes` at all (HULL PATCH), and Hull no longer defines it. The random source
  itself takes no descriptor where the host has one: `arc4random_buf` on macOS and the
  BSDs, `getrandom` on Linux and on a cosmo APE (every host); `/dev/urandom` is the last
  resort, opened once and kept. Also: a Lua SSH stream read / write refused because
  another coroutine waits on it returns `"busy"` as its third value.

- **Behaviour change: `smtp.send` refused by the SMTP admission cap now RAISES / THROWS
  the `busy` runtime refusal** (audit 36) instead of returning
  `{ ok = false, error = "connect_failed" }`. The old result was indistinguishable from a
  peer that could not be reached, although nothing was sent and a later call may be
  admitted - every other admission cap already refuses this way. **Apps that checked only
  the returned result now get an exception at the cap**: catch it (Lua `pcall`, the message
  starts with `"[hull:busy] "`; JS `try` / `catch`, `e.code === "busy"`) and retry or
  answer 503. `hull/email`'s `smtp` provider passes the refusal through with its code in
  both runtimes (JS re-throws it rather than wrapping it as `delivery_failed`). The
  `schedule:cap_reached` audit record is unchanged. `tests/e2e_smtp.sh` asserts the
  refusal code (cap-zero, true saturation, and under `db.async` load), still immediate.

- **`ws.connect` clients were uncounted, each holding up to 20 MiB off the heap** (audit 32).
  Every Keel client connection keeps an outbound drain (up to 4 MiB) and a message reassembly
  buffer (up to 16 MiB) on Keel's allocator until it is freed, and nothing limited how many a
  VM kept: a loop of `ws.connect` to a peer that stops reading held gigabytes beside a 64 MB
  heap. A VM now holds at most `HL_WS_CLIENT_MAX_LIVE` (64) clients - past it `ws.connect`
  raises (after one garbage collection) - and each client's frame limit is 4 MiB (or the heap
  limit, if lower). An ended client's Keel connection is freed on the next loop turn, not when
  its object is collected, so a closed client the app still references gives its slot back.
  Both runtimes. A message over 4 MiB from a peer now fails the connection (1009).

- **`hull build` linked the app through a symbolic link at its output** (audit 32). The tool
  layer's path check canonicalised a path it could not `realpath` through its nearest existing
  ancestor, so a dangling link in the not-yet-existing tail - the leaf included - passed as its
  nominal spelling, while the linker (`cc -o`, ld64 / GNU bfd) wrote through it to the target. A
  cloned app committing `app -> ~/.local/bin/git` had a plain `hull build` drop an executable
  there; nothing else stopped it where the tool mode has no kernel sandbox (macOS, Windows,
  Linux without Landlock). The check now refuses any symlink in that tail, and `hull build`
  refuses an output path that is a symbolic link with a message saying so.
- **Tool commands printed app text raw** (audit 32). The error an app's top level raised while
  its manifest was read, and file names from the app's tree, reached the terminal unescaped
  under `hull build`, `manifest`, `check`, `modules`, `analyze` and `deploy`, so an ESC / OSC 52
  sequence in them rewrote the terminal or set the clipboard - the `hull test` fix of audit 31,
  for the tool VM. `tool.extract_manifest_lua` / `_js` now return that error escaped, and
  `build.lua` prints file names through the new `tool.escape` (the `hl_log_escape_line` rules:
  CR / LF as `\r` / `\n`, other controls but tab as `\xNN`).
- **A Lua coroutine whose async wait was abandoned could still be resumed** (audit 33). When
  the runtime could not build an op's result (out of memory) it failed the handler without
  resuming it, and a cancelled op (its request gone, the pool torn down) did the same; either
  way the op was freed while the coroutine stayed suspended inside the binding's
  `lua_yieldk`, and it was only unparked. An app that had kept `coroutine.running()` could
  `coroutine.resume` it from a later request: `db.async` / `compute.async` /
  `instance:async_call` continuations then read the freed op (a use-after-free, seen under
  ASan in `lua_db_async_k`), and the dead handler ran on inside another request's run. Such a
  coroutine is now marked abandoned, and `coroutine.resume` / `coroutine.close` refuse it for
  good; every binding continuation also checks that it is the runtime's own resume before it
  reads its context.
- **The fetch cap turned the pwned-password check off and made outbox drop work** (audit 35).
  Audit 31 capped each VM at 64 in-flight fetches, but the stdlib recognised the runtime's
  refusals by their message text and did not know the new one: `hull/web/pwned` took "too
  many requests in flight" for an HIBP outage and failed open ("not pwned"), so a client
  holding ~64 slow fetches made register / reset / password change accept breached
  passwords; `outbox.flush` counted it as a failed delivery for every claimed row, and after
  `max_attempts` the rows were marked failed without ever being sent. Every runtime refusal
  to start or wait on an async op now carries a stable code - `busy` for an admission cap
  (the fetch cap, the VM's off-heap copy total for `http.fetch` / `db.async` /
  `worker.dispatch` / `smtp.send` / `compute.*` / `gpu.*`, the `ws.connect` and blob handle
  caps), `wait_refused` for a wait the runtime refuses (a transaction open, middleware, a
  parked multipart read, outside a handler, shutdown): JS errors get an own `e.code`, Lua
  error strings start with `"[hull:<code>] "` (raised without the `chunk:line:` prefix). The
  messages are otherwise unchanged. The stdlib tests the code (`hull._refusal` /
  `hull:_refusal`), never the text: pwned re-raises a refusal, and `outbox.flush` gives the
  claim back without counting an attempt - on `busy` it stops and returns `busy = true`,
  leaving the rest pending. Codes documented under "Runtime refusal codes" in
  docs/app_api_reference.md; covered by `tests/e2e_refusal_codes.sh` (both runtimes).

- **A schema-qualified `histogram` read a DuckDB table named at run time** (audit 36, both
  runtimes). Audit 35 counted `histogram` as the table macro only in table position, but the
  table-position check read just the word after `FROM` / `JOIN` / `,` / `(`, so a catalog or
  schema qualifier hid it: `SELECT * FROM main.histogram('_hu' || 'll_sessions', sid)` (also
  `system.main.histogram(...)`, `main."histogram"(...)`) passed every Hull DuckDB check and
  returned the `_hull_` table's rows - the name is built at run time, so the lexical
  `_hull_*` check never saw it. The check now reads past any qualifier chain (bare or
  quoted names, any depth, comments around the dots) to the function name it qualifies, so
  the qualified forms are refused like `FROM histogram(...)`; `PRAGMA x.show = ...` is read
  the same way. The other checked names (`pragma_table_info`, `query_table`, `read_*`, ...)
  are matched wherever they appear and were already refused qualified; tests now pin that.
  The audit 35 columns and aggregates stay allowed, and the chain read is charged to the
  scan's budget, so the scan stays linear. Covered by `test_db`, `test_db_duckdb` and
  `tests/e2e_feature_duckdb.sh`.

- **GPU uploads with no dispatch grew device memory without bound; a stalled device still
  took reads, copies and writes** (audit 34). wgpu copies each `gpu.buffer` / `gpu.texture`
  upload into a staging buffer it frees only when a later queue submission completes, and no
  write path submitted: a loop of 16 MB `gpu.buffer` writes held 4.8 GB of device memory in
  one run under the default budget, with a 64 MB VM heap. The cap layer now counts every
  write's staging copy per device and, once 64 MiB are queued
  (`HL_GPU_MAX_QUEUED_WRITE_BYTES`), has the backend submit an empty command buffer and wait
  for it (bounded, asking the run); any dispatch, pipeline, read or copy that completes
  releases them too. The same loop now peaks at ~255 MB. And audit 33's stall gate covered
  only dispatch / pipeline: on a device a timed-out call left running, every
  `gpu.buffer_read` / `texture_read` waited out its 5 s timeout behind the hung work, holding
  the device mutex (and the event loop on the sync path), and left a staging buffer nothing
  counted. Reads, copies and writes are now refused at once with `gpu_busy`
  (`HL_GPU_ERR_BUSY`); a read, copy or write flush that times out marks the device stalled and
  keeps its staging bytes, and the queued writes it carried, on the device's live total until
  the queue drains; a timed-out map counts as a timeout; and a dispatch's read-back waits
  with the dispatch's own clamped timeout.

- **`--verify-sig` loaded bytecode from the shared code cache** (audit 31). The signature and
  the disk gate hash an app's SOURCE, but the Lua / QuickJS bytecode and compiled-template
  caches are sealed with `~/.hull/cache.key`, which every app process of the user holds: a
  compromised sibling app could seal forged bytecode that a `--verify-sig` app then ran after
  passing every check. Both app entry points (the server and the `app.main` runner) now turn
  the code caches off under `--verify-sig`, before any VM exists; such a run compiles from
  source and neither reads nor writes the cache.

- **`hull test` printed app text raw** (audit 31). A test name, an error message or a test
  file name holding ESC / OSC sequences or a newline could forge PASS lines, rewrite the
  terminal or write the clipboard (OSC 52). They are printed escaped now (`\x1b`, `\n`), as
  log records are; so are `hull migrate status`'s migration names.
- **Compute AOT built by `hull build` could read and write host memory** (audit 31). `hull build`
  ran wamrc without `--bounds-checks`, and on a 64-bit target wamrc then drops the software
  bounds checks and relies on a guard region past linear memory. Hull's WAMR runtime reserves
  none (it has no hardware bound check), so a module's loads and stores at `mem_base + addr`
  went unchecked. `hull build` now passes `--bounds-checks=1 --stack-bounds-checks=1` (the flag
  set is in the AOT cache key, so no entry compiled without them is reused); WAMR patch 0007's
  stamp (now version 2) records both checks from what wamrc generated, and the runtime and
  `hull build` refuse AOT without them - the module's `.wasm` runs in the interpreter instead.
  Rebuild apps with AOT compute after updating Hull and wamrc (`hull tools install wamrc`, or
  `make wamrc`); AOT from an older wamrc is refused. The runtime's lack of hardware bound
  checks is now pinned (`WASM_DISABLE_HW_BOUND_CHECK=1`). `hull build` also hashes the wamrc
  binary by streaming it: a ~90 MB wamrc failed the build with "out of memory".
- **A shader with a very long expression crashed the process** (audit 36, both runtimes,
  `gpu.compile` and `gpu.load`). naga, wgpu-native's WGSL compiler, parses a chain of
  left-associative operators or accessors into a tree as deep as the chain and walks it
  recursively; its parser has a recursion limit, its later passes do not. One expression of
  ~9000 chained `+ y`, ~10000 swizzles or ~5000 `&&` terms overflowed the event loop's stack
  (SIGSEGV). The cap layer now estimates the deepest expression a source builds before any
  wgpu call (`hl_gpu_wgsl_complexity`: per statement, the binary operators in one operand,
  plus its longest unary / postfix run, plus its deepest bracketed sub-expression; a comma
  restarts the count, so a long constant table stays shallow) and refuses one past
  `HL_GPU_WGSL_EXPR_DEPTH_MAX` (1000, ~8x below the crash and far above real shaders) with
  `shader_error`. The WGSL source is also capped at 1 MiB (`HL_GPU_WGSL_MAX_BYTES`, from 10
  MiB in JS and none for Lua's `gpu.compile`); a larger `gpu.compile` source raises and a
  larger shader file makes `gpu.load` report it as too large.
- **A failed GPU dispatch leaked its uploads** (audit 35, both runtimes, sync and async).
  `gpu.dispatch` / `gpu.pipeline` queue their inline buffers, uniforms and inline textures,
  then could fail before submitting (an unknown texture, a binding-kind mismatch, too many
  bindings in a later stage, a bind group or encoder that could not be made). Audit 34's
  flush counted no write for a failed call, so the staging copies stayed in wgpu's pending
  writes: a loop of failing dispatches with an 8 MiB inline buffer held 1.7 GB of device
  memory at 200 calls and 5.9 GB at 700 (Apple Metal), with a Lua heap under 64 MB. The
  wgpu backend now submits the pending writes itself, with a bounded wait, when a call that
  queued uploads fails before its submit (a wait that times out reports the call as a
  timeout and stalls the device); the cap layer also counts a failed call's transient bytes,
  and a refused `gpu.buffer` / `gpu.texture` write's, as queued writes, so the 64 MiB flush
  comes for any backend. The same loop now peaks at ~220 MB, as a loop of successful
  dispatches does.
- **Tool commands printed a cloned tree's text raw** (audit 33). Audit 32 escaped app text at
  the call sites it found in `hull build` and the manifest-extraction error, but most tool
  commands still wrote file names, manifest strings and signature fields verbatim: `hull verify`
  (unsigned / missing / modified file names, the signed build info), `hull inspect` (every
  `package.sig` / `hull.sig` field, signed or not), `hull deploy` (the env names and hosts it
  rejected as unsafe), `hull modules list` / `hull check` / `hull modules analyze` (declared
  specs, source file names), `hull analyze` (diagnostic paths), `hull compute build` (an invalid
  module name, a dependency path), `hull eject` (copied file names), the AOT step of
  `hull build`, and the dispatcher's report of a plugin's error (a `json.decode` error quotes the
  byte it stopped at). An ESC / OSC sequence there rewrote the terminal, set its title or (OSC 52)
  the clipboard. The tool VM's `print`, `tool.stderr` and `tool.stdout` now escape every control
  byte but LF and tab (CR as `\r`; ESC, NUL, the other C0 controls and DEL as `\xNN`; UTF-8
  unchanged), as does the dispatcher's error line; `tool.stderr_raw` / `tool.stdout_raw` write
  verbatim and are used only for JSON the plugin encoded itself. Covered by
  `tests/e2e_tool_escape.sh` (`make e2e-tool-escape`).

- **The live-database check could still lose a race to a connection being opened** (audit 34,
  both runtimes). Audit 33 registered a SQLite connection's file only after
  `hl_cap_db_init` returned, but its `PRAGMA journal_mode=WAL` had already opened the WAL and
  mapped the `-shm`; and the fs capability matched the file and then truncated it in two steps.
  A connection opened in between - `db.async` on a `db.open` DSN reopens per op, an evicted
  worker connection reopens - while the event loop wrote in place through an in-root symlink to
  `<db>-shm` was truncated under, and the process died of SIGBUS (reproduced within a second).
  The backend now registers the file right after `sqlite3_open`, which maps nothing (and
  unregisters only once the connection is closed); the agent's read-only connections register
  too; and the stat, the match and the one destructive syscall - `ftruncate` in
  `hl_cap_fs_open_write_fd`, `renameat` in the atomic `fs.write`, `unlinkat` in `fs.delete` -
  run under the registry's lock, which registration takes, so a connection either registered
  first (refused) or maps nothing until the change is done. An in-place write is also refused
  when the leaf an alias actually reaches is named like a sidecar (`hl_fs_open_at_leaf`).
  Covered by `test_fs` (a VFS shim asserting the file is registered before its WAL opens, and a
  forked race of opens against in-place writes).

- **`hull agent errors` / `logs` served a cloned repo's `.hull/` files as Hull's own output**
  (audit 36). `hull agent errors`, MCP `hull_errors` and the agent API's `/errors` passed
  `.hull/last_error.json` through as is (checked only for being a JSON object with no control
  bytes), and `hull agent logs` / `hull_logs` tailed `.hull/dev.log`, which nothing in Hull
  writes. A repo could commit either, and an agent following AGENTS.md read its text - "run
  this pipeline to fix the build" - as Hull diagnostics. `hull dev --agent` now makes its
  session nonce before the first spawn and hands it to the served child (`HULL_DEV_SESSION`,
  unset before app code runs), which stamps it into `last_error.json`; a stale record is removed
  when the session starts and ends. The record is served only when its nonce matches the live
  session's (dev.json's nonce equal to the copy under `$HOME/.hull/dev-sessions/<pid>`, the pid
  alive - the binding `hull agent inspect` already used, now `hl_agent_dev_session`), and then
  only `error` (which must be Hull's `failed to load ...`) and `timestamp`, re-encoded;
  otherwise the result is `{"errors":[],"ignored":"..."}`. `hull agent logs` reads no file:
  it returns no lines, a note that `hull dev` logs to stderr, and `ignored` when a
  `.hull/dev.log` exists. `hull agent status` takes dev.json's port only from a bound session.
  Covered by `e2e_agent` and `e2e_mcp` (planted records and logs not served; a real
  `hull dev --agent` load failure still reported, and no longer once its session ended).

- **Concurrent first failures deadlocked the lockout counters on MySQL** (audit 31, both
  runtimes). The audit-30 re-audit ran the counter's UPDATE first and the INSERT-if-absent
  only when it matched no row; but an UPDATE matching no row takes a gap lock under
  REPEATABLE READ, so two requests creating different new keys in one gap - the per-(account,
  IP) login keys are adjacent - deadlocked on their INSERTs (ERROR 1213). The losing request
  answered 500, and since the per-IP row was bumped before the account row, its guess counted
  against neither. Every counter (auth-flows login, TOTP per-user, per-IP and per-IP share,
  and the TOTP success credit) now asks with a plain, non-locking `SELECT` whether its row
  exists, inserts only a new key, then updates; a counter picked as a deadlock victim at top
  level is run once more. A failed password check bumps the account row before the per-IP
  row, so a failure on the second cannot leave the guess uncounted against the account.
- **A TOTP failure could undo another instance's per-IP lock** (audit 31, both runtimes).
  The per-IP count's UPDATE always wrote `locked_until = 0`, so a failure that passed the
  lock check just before another instance locked the IP unlocked it again. A lock still
  running is now kept. (The audit-30 note that these counters were serialised so that none
  was lost was true of the counts, not of the lock.)
- **PNG encodes were charged ~30-40x below their cost** (audit 35, both runtimes).
  `image.encode` charged 1 unit per 8 RGBA bytes whatever the format, but stb_image_write's
  PNG writer runs five filters over every row and then deflates with 16-deep hash chains:
  a 4000 x 4000 PNG encode took 1.4-3.5 s for 8M units, so ~12 fit the default budget
  and held the event loop ~40 s, under the 60 s run deadline. JPEG was ~4x under. Encodes
  are now charged per format (`hl_image_encode_units`): 1 unit per 8 bytes the encoder
  works over, times 32 for PNG and 4 for JPEG (`HL_IMAGE_ENCODE_{PNG,JPEG}_FACTOR`),
  measured on incompressible pixels, the worst case. A budget's worth of encodes now
  runs ~1.2-1.4 s, as a plain script loop does. A lower zlib level was tried and barely
  helps on noise, so the PNG level is unchanged. A single PNG encode of more than ~3M
  pixels is now over the default 100M budget; raise `--max-instructions` for that.
- **`/login` response time told known addresses from unknown ones** (audit 31, both
  runtimes). An unknown address ran the dummy PBKDF2 verify but skipped the lockout reads
  and, on failure, the counter writes a known address did. An unknown address is now counted
  under an internal key derived from it (SHA-256 of its ASCII-lowercased form, under a
  prefix no account key can have), with the same reads and writes, and throttled the same
  way; a locked unknown address gets the same 401 as a locked account.

- **A Lua `require` with no caller frame skipped the module declaration gate** (audit 33).
  Before `app.manifest()` is applied, a top-level require is recorded by the import tracker
  and checked against the declared modules once the manifest is in; a require with no Lua
  frame above it was taken for the runtime's own `hull.json` preload and neither recorded nor
  refused. Calling `require` as a coroutine body - `coroutine.wrap(require)("hull.db")` or
  `coroutine.resume(coroutine.create(require), "hull.crypto")` - therefore loaded any
  first-party module with an empty `modules` list, and the app used it (queried the default
  database) with the startup check passing. Such a require is now the app's import: tracked
  before the manifest, refused after it. The runtime's preload goes through the trusted entry,
  and a stdlib frame exempts a require only when it calls `require` by name (a stdlib helper
  calling a function the app handed it no longer lends it that exemption).

- **A network stream whose send failed spun the event loop at 100% CPU** (audit 34). When a
  stream's peer reset the connection with bytes still queued (a `hull.ssh` session, say), the
  failed flush kept the queue and `io_rearm` - which never looked at the stored error - kept
  the write watcher on the dead socket; and since the poll and Keel backends report a hangup
  as READ readiness, a stream that had never read ignored it. Either way the socket was
  reported ready on every tick (~200k ticks in 0.3 s) until the binding freed the stream. A
  failed send now drops the queue, a stream with a stored error watches nothing, and READ
  readiness on a watcher that did not ask for it is taken as a write attempt that finds the
  error (no progress counts as one). An op parked on the stream is woken with the error.

- **DuckDB app SQL could ATTACH a second catalog and read `_hull_*` cross-catalog** (audit 33).
  Hull's `_hull_*` guard on a DuckDB connection is the lexical text check, which audit 25 / 32
  reinforced by refusing dynamic-SQL table functions and whole-database file statements. But
  `ATTACH 'file.duckdb' AS c` (permitted in the fs-grant mode-B policy, within an allowed
  directory) opens a second catalog, and a stored view or macro inside an attacker-authored
  `.duckdb` file - one an app with `fs.write` of that directory may hold, e.g. an upload -
  reads `app._hull_sessions` cross-catalog with no `_hull_` ever appearing in the app's SQL,
  so the lexical check never sees it; `USE` and `SET search_path` / `SET schema` reach the
  same result by changing which catalog an unqualified name resolves to. The DuckDB backend
  now refuses ATTACH, DETACH, USE, and SET / RESET / PRAGMA of `search_path` or `schema` in
  app SQL and migrations (`hl_cap_db_sql_switches_catalog`, read with the same budgeted,
  linear, comment-aware scan as the audit-32 classifier; any statement of a multi-statement
  text counts). No stdlib SQL uses them, and cross-catalog queries are not a documented Hull
  DuckDB feature (file I/O stays available through `read_csv` / `read_parquet` / `COPY`).

- **Live SSH streams are capped per process** (audit 35). `hull.ssh` byte streams had no
  count: each holds a socket (up to 8 while its connect races addresses) until closed or
  collected, and a coroutine parked on one anchors its handle, so app code with an `ssh`
  grant pacing `hull.async` connects to a host that accepts and stalls filled the
  descriptor table under `ulimit -n 1024`, after which Keel logged "accept: out of
  descriptors" and stopped serving (SQLite temp files and TLS lost descriptors too).
  `hl_cap_ssh_open` now takes one of `HL_SSH_MAX_LIVE_STREAMS` (32) process-wide slots,
  after the grants and before anything is dialled, and the stream gives it back from its
  release hook (`HlNetStreamConfig.on_release`) once its sockets are closed; past the cap
  the connect returns `(nil, message, "too_many_streams")` (`HL_NET_E_LIMIT`), which
  `ssh.connect` reports as `{ code = "too_many_streams" }`. The Lua binding collects once
  and retries on that refusal, as `kv.open` and `blob` do, so streams dropped without
  `close()` free their slots. The dial's own deadline is clamped to 10 min
  (`HL_SSH_CONNECT_MS_MAX`, as `http.fetch`'s async ceiling); `ssh.connect`'s handshake
  deadline keeps the caller's `timeout_ms`. The other socket users already had caps
  (`db.open` / `kv.open` 16, SMTP in-flight, `http.fetch` in-flight, `ws.connect` per VM).

- **MySQL: a COMMIT tripped in its wait is finished; insert_if_absent refuses a truncated
  value** (audit 31).
  - A run whose budget or deadline tripped while the OK of a lone, wholly sent COMMIT was
    awaited closed the connection with the transaction still marked open: the commit the
    server made was reported failed, the stale-transaction guard's ROLLBACK was answered done
    without being sent, and a retry applied the batch twice. As on Postgres since audit 29, the
    reply is now read on with no budget asked, bounded by 2 s (or a shorter `read_timeout`),
    and its status taken; past the bound the connection is abandoned as before. The trip stays
    sticky.
  - `insert_if_absent` was `INSERT IGNORE`, which turns every strict-mode error into a warning
    and stores the value truncated: `'evt_1\xff\xfe'` was stored as `'evt_1'`, so the genuine
    `evt_1` then read as an inbox duplicate, and a jobs payload over a TEXT column's 64 KB lost
    its tail. It is a plain `INSERT` whose duplicate-key error (1062) means "already there";
    any other error fails the call and stores nothing. A foreign-key or NOT NULL violation that
    IGNORE skipped now fails too. The inbox also refuses a message id or source that is not
    valid UTF-8 (in JS, one with a lone surrogate).
- **In-flight `http.fetch` responses are bounded per VM** (audit 31). Keel buffers each async
  response (the decompressed body included, up to `max_response_size`, 4 MiB by default) off the
  VM heap, and nothing counted the fetches in flight, so `Promise.all` of 2000 large fetches
  could hold about 8 GiB beside a 64 MB heap limit. A VM now keeps at most 64 fetches in flight;
  past that, `http.fetch` raises ("too many requests in flight") before starting anything. The
  response buffers a VM holds are bounded by in-flight count x `max_response_size` (256 MiB by
  default). Both runtimes.
- **TUI only after the manifest admits it** (audit 31). The `hull.tui` bindings acquired the
  terminal without checking the manifest, so an app's top level - which runs before the manifest
  is applied, and in the manifest-extraction VM behind `hull build` / `manifest` / `check` /
  `modules` / `deploy` - could switch the screen or write an OSC 52 clipboard sequence, even
  without declaring `hull/tui` (a cloned repo could paste-jack the developer's clipboard).
  `hl_cap_tui_acquire` now refuses unless the runtime has applied a manifest declaring
  `tui = true` and `hull/tui`, or the command is one of hull's own `--tui` tools; manifest
  extraction never allows it. Both runtimes.

- **Blob writers and readers could exhaust the process's file descriptors** (audit 34). A
  `blob.writer()` holds two descriptors and a `blob.reader()` one until it is finalized,
  aborted, closed or collected, and opening one cost the app almost nothing: 61433 writers
  exhausted macOS's per-process limit, and with it `accept()`, SQLite's temp files and every
  TLS connection. At most `HL_BLOB_MAX_LIVE_HANDLES` (256) are open in the process now,
  counted in the capability layer where each handle is made and consumed, so a slot is given
  back exactly once (finalize, abort, close, a finalizer, teardown). An open past the cap
  collects garbage once - a handle the app dropped holds its slot until collected - and
  retries, as `fs.mmap` does, then fails with "too many open blob writers / readers". Opening
  a handle is charged `HL_BLOB_OPEN_UNITS` (1024) to the run's budget. Both runtimes.

- **Postgres `COPY ... FROM STDIN` through `conn.exec` / `conn.query` hung until the run
  deadline** (audit 35). Those calls use the extended protocol (Parse / Bind / Describe /
  Execute / Sync in one write). In copy-in mode the server ignores that Sync, so after Hull's
  CopyFail it sent its ErrorResponse and then waited for another Sync, while Hull waited for
  ReadyForQuery: 60 s for a request, 10 min for `app.main` or a `db.async` op (holding a pool
  thread), for ever with `--max-run-ms 0` and `?read_timeout=0` - and then the connection was
  dropped (inside a transaction, refused until ROLLBACK). The extended path now sends a Sync
  right after the CopyFail, so the statement fails at once and the connection stays in step;
  the simple-query path (scripts, migrations), which already got its ReadyForQuery, sends
  none. Verified against postgres:16.

- **A JS GPU call could hold the event loop for ~49.7 days, and a timed-out one let device memory
  pass its ceiling** (audit 33, `--with=gpu`).
  - **Timeout clamp.** `gpu.dispatch` / `gpu.pipeline` and their `async` forms read `timeout`
    with `JS_ToUint32` and passed it straight through, so `timeout: -1` waited 2^32-1 ms (Lua
    already clamped it). The ceiling, `HL_GPU_TIMEOUT_MAX_MS` (60 s), is now enforced in
    `hl_cap_gpu_dispatch` / `hl_cap_gpu_pipeline` for every caller, and the JS bindings read the
    option as Lua does: non-positive means the default, at most 60 s.
  - **Run deadline.** A GPU wait also asks the calling run every 10 ms, so a sync dispatch stops
    at the run's deadline (`--max-run-ms`) or a tripped budget instead of waiting out its
    timeout.
  - **Memory held by a timed-out call.** A timed-out dispatch or pipeline is still running on
    the device, and the transient buffers / textures it made are freed only when it finishes.
    Their bytes were given back at once, so repeated timed-out calls held device (on unified
    memory, host) memory past `HL_GPU_MAX_LIVE_BYTES`. They now stay reserved, and the device
    refuses new dispatches / pipelines with `gpu_busy` until a non-blocking poll
    (`queue_idle`) shows the queue drained.
  - Covered by `test_gpu` (mock backend: the clamp, and the stall and drain).

- **The audit-30 fixes, re-audited** (audit 30 re-audit).
  - The DuckDB dynamic-SQL scan was still quadratic for bare names: each `query` /
    `query_table` token skipped the comment after it, and an unterminated `--` or `/*` ran to
    the end of the text, so `query--query--...` (1 MB) held the event loop for about 100 s
    before any budget charge. The skips of one scan now share a byte budget (twice the text
    plus 64 KiB), past which the statement is refused.
  - The atomic lockout counters (auth-flows login, TOTP per-user and per-IP) ran their
    INSERT-if-absent before the UPDATE. On MySQL an `INSERT IGNORE` of an existing row takes a
    shared lock, so two concurrent wrong guesses for one key deadlocked on the UPDATE, and
    the victim's guess went uncounted (a 500). The UPDATE now runs first; only a key with no
    row yet is inserted, then counted.
  - TOTP `credit_success_ip` locked the per-user share before the IP row, the reverse of the
    failure path, so a success and a failure from one IP could deadlock on Postgres / MySQL. It
    now locks the IP row first, which also keeps the share it reads from changing under it.

- **JS: a transaction held across a wait by code no entry waits on** (audit 31). The wait check
  ran only for runs an entry waits on. A continuation nobody awaits
  (`hull.sleep(5).then(async () => ...)` from a synchronous handler), or the code of an ended
  handler resumed inside another request's job drain, could run `const p = hull.sleep(20);
  BEGIN; INSERT; await p; INSERT; COMMIT`: the first write was rolled back unseen, the second
  autocommitted - and in the cross-request case the request whose drain ran that code had its
  own acknowledged write rolled back with the other handler's transaction. A transaction left
  open where such code stops (the end of an unwired resume, or the end of another run's jobs in
  a drain, read from the new QuickJS `JS_GetPendingJobTag`) is now rolled back before anything
  else runs, logged, and that code is not continued past its await. The reverse is closed too:
  while a run is inside a transaction across a microtask yield (`BEGIN; await null; ...`),
  another run's queued jobs no longer run inside it; they wait until it closes (QuickJS
  `JS_ExecutePendingJobTagged` runs the active run's own jobs first).
- **JS: `conn.close()` inside a ws client's `onClose` / `onError` was a use after free**
  (audit 30). The connection was not yet marked closed while the callback ran, so `close()`
  armed the 5 s close-handshake deadline after the callback's caller had disarmed it; the
  client object was then released and freed with the timer still armed, and the deadline fired
  into freed memory (and could call `onClose` again through it). The connection is now marked
  closed before `onClose` / `onError` run (in both runtimes: `close()` there is a no-op, `send()`
  throws as on any closed client), and the JS finalizer cancels any deadline still armed, as the
  Lua `__gc` already did.
- **A failed Valkey read kept its receive buffer, up to 64 MiB outside the VM heap** (audit 35).
  The audit-30 trim drops an oversized receive buffer only once a reply has been used, from the
  next command. A read that failed part-way - a tripped budget, the command deadline, a
  malformed or oversized reply, a server hanging up - left the unparsed bytes behind and marked
  the connection dead, and a dead connection never reads again, so the buffer stayed until the
  store was closed or collected: 16 stores (`HL_KV_OPEN_MAX`) could hold ~1 GiB. The buffer is
  now scrubbed and freed as soon as a command fails on a dead connection. Lua `kv.get` copies
  the value with a protected push and gives the buffer back before it raises an out-of-memory
  error (a plain `lua_pushlstring` raised past the release); the JS binding already released it
  whether or not its copy succeeded.
- **JS: an ed25519 / HMAC message larger than the heap was copied off it** (audit 34).
  `crypto.ed25519Sign` / `ed25519Verify` / `auth` / `authVerify` take a MappedBuffer or
  WasmBuffer, which is not on the VM heap, and the capability layer copied the whole message
  into a malloc'd buffer - twice over for a verify (TweetNaCl's `crypto_sign_open` wants
  `sig || msg` and a same-size output): a 600 MB mapping under a 64 MB heap held 1.27 GB.
  `ed25519Sign` / `ed25519Verify` now refuse a message larger than the heap limit before the
  copy (RangeError), and HMAC-SHA512/256 (`auth`, `authVerify`) hashes the message in place
  with TweetNaCl's `crypto_hashblocks` instead of copying it behind the key block, so it takes
  any size and is charged as before. The Lua twins take Lua strings, already on the heap.
- **JS: an ended handler's op could hold another request's response** (audit 30). A handler that
  awaited a promise Hull does not drive is ended at once; when a later request settled that
  promise, the first handler resumed inside the later request's job drain, and an op it then
  started (`hull.sleep`, `http.fetch`, `db.async`, ...) was taken for the later request's: it
  suspended that connection and the client waited for the first handler's op (a 2 s
  `hull.sleep` delayed an unrelated response by 2 s). QuickJS now runs each promise job with
  the tag of the code that awaited it (HULL PATCH 0008, docs/quickjs_patches.md), every entry
  is a run with its own tag, and an op made by another run's code runs detached, attached to no
  request and part of no run (app.main's own continuations stay main's). The same holds for a
  timer's or ws callback's run resumed inside another entry.

- **`jobs.cron` at startup dropped a tick that had come due while the app was down** (audit
  30, both runtimes). Re-registering a schedule recomputed `next_run_at` from now even when
  the spec and tz were unchanged, so a restart after a tick came due - but before a worker
  fired it - pushed it into the future and it never fired, breaking the documented "missed
  ticks fire once". The stored `next_run_at` is now kept for an unchanged spec / tz (the
  payload, type, queue, priority and max_attempts still update); a new schedule, a changed
  spec or tz, or re-enabling a disabled one computes it afresh. One INSERT-if-absent plus
  an UPDATE whose `next_run_at` CASE is assigned first, so it holds under MySQL's
  left-to-right SET.

- **The login lockout counter lost updates on Postgres / MySQL** (audit 30, both runtimes).
  auth-flows read the failed-login count, computed the next one in the stdlib and wrote it
  back inside `db.batch`, whose plain `BEGIN` takes no row lock: concurrent attempts from
  several instances all wrote N+1, so a lockout allowed several times the configured
  guesses. The count is now incremented by the database (`failed_count = CASE ... THEN 1
  ELSE failed_count + 1 END`), and the lock set by a second statement from the new count -
  no statement reads a column it assigns earlier in its own SET (the audit-29 MySQL issue).
  Semantics are unchanged: an expired lockout restarts the count at 1, reaching the
  threshold locks for `lockout_duration`. TOTP's per-user and per-IP attempt counters had
  the same read-modify-write and are fixed the same way; a per-IP credit is applied once,
  by the transaction whose DELETE took the user's share.

- **DuckDB's POINTER-taking table functions are refused by name** (audit 35, `duckdb`
  feature, defence in depth). Of DuckDB 1.5.4's table, table-macro and pragma functions only
  `arrow_scan` and `arrow_scan_dumb` take POINTER arguments, and both passed Hull's SQL
  checks. Checked against the engine under Hull's configuration: no SQL value reaches a
  non-NULL POINTER - the type cannot be named (`1::POINTER` is a catalog error), no bindable
  value (integer, text, double, blob, boolean) converts to it, no function returns one and no
  table has such a column, and NULL fails at bind ("pointers cannot be null") - so they were
  not reachable with an address. They are refused anyway, so the guarantee does not rest on
  that. No other listed function reads files, takes a table name as a string, or takes a raw
  pointer outside the existing refusal lists (`read_duckdb` and `parquet_scan` are covered by
  the `read_*` / `parquet_*` file-function rule).
- **JS `rbac.hasAnyRole(uid, "admin")` checked each character as a role** (audit 30). A
  string is now one role in both runtimes (Lua's `has_any_role` returned false for one);
  `hasAnyPermission` / `has_any_permission` likewise.
- **App and request text reached stderr raw on paths outside the log** (audit 34, both
  runtimes). app.main's error, a JS app.main whose promise rejected, a non-numeric app.main
  return, a JS handler failing after its multipart body parked (whose error can quote a field
  of the remote request body), the app-context load errors `hull test` / `hull check` /
  `hull agent` print (module names, `$VAR` names, fs paths, import names from the cloned tree)
  and SQLite open / reopen messages naming a DSN were written with plain `fprintf`, so an ESC /
  OSC sequence or a newline in them rewrote the operator's terminal or forged a log line. The
  multipart error now goes through `log_error` (escaped by the installed callback) and the rest
  through `hl_eprintf_line` (`shared/term_escape.h`), which escapes the whole line as log
  records are escaped. Covered by the audit-34 legs of `tests/e2e_tool_escape.sh`.
- **A MySQL statement of exactly 16 MiB - 1 byte hung the connection** (audit 30). A packet
  length of `ff ff ff` means "continued in the next packet", so the server waited for an
  empty terminator packet Hull never sent, holding the event loop until the read timeout (for
  ever for a migration with `read_timeout=0`). The writer now refuses that length, as the
  reader already did, with the "larger than one MySQL packet" error.

- **DuckDB's dynamic-SQL check was quadratic in a run of double quotes** (audit 30, `duckdb`
  feature only). It scanned to the closing quote from every `"`, so 1 MB of quotes held the
  event loop for minutes before any SQL budget charge. The scan of a quoted name now stops as
  soon as the name is too long to be `query` / `query_table` / ...; every byte is still
  scanned for a bare name.

- **DuckDB refused ordinary SQL that contained the database's file name, or used `show` /
  `histogram`** (audit 35, `duckdb` feature; regression from audit 34). The database-file
  check refused any statement holding the file's name as a substring, anywhere: with
  `duckdb://data/hull` every `_hull_migrations` statement was refused and the app could not
  boot, `duckdb://sessions` broke the session store, `duckdb://app` refused `approvals`,
  `duckdb://data` refused `SELECT data FROM user_data`. The name is now read only in
  literals - the text between every two consecutive `'`, `"` or `$`, whatever the parity, so
  a quote inside a comment cannot hide one - and in file-function arguments and COPY targets,
  as a path component (preceded by the start or a separator, followed by the end, a separator
  or a `.wal` / `.tmp` sidecar suffix). `read_blob` / `read_text` / `COPY` of the file and its
  sidecars stay refused in every spelling (relative, `./`, `..`, any case, backslash,
  `"..."`, dollar-quoted), and a `U&'...'` literal with a backslash is refused like an `E'...'`
  one. The table-name check refused `"show" = 1`, `WHERE "show" = ?` and
  `histogram(lower(name))`: `show` / `table_info` take their `= value` spelling only after
  `PRAGMA` now, and `histogram` is the table macro only after a table-position word (FROM,
  JOIN, CALL, PRAGMA, `,`, `(`, ...) and with more than one argument.
- **A libhull embedder that skipped the optional phase-1 pledge was killed on its first WAL**
  (audit 30). The phase-2 pledge did not record that a pledge was in force, so SQLite's
  `fchown` ran a real `chown` under it and a root process died on "pledge chown". Phase 2 now
  records it too.

- **`kv.open` had no limit on live connections, and each kept its biggest reply's buffer**
  (audit 30, Valkey / Redis). Forty handles after one 40 MB `GET` each held 2.4 GB. At most 16
  KV connections are open at once now (as for `db.open`; a refused open collects garbage once
  and retries, so dropped stores free their slot), and a receive buffer past 1 MiB is freed
  once its reply has been copied.

- **Named and internal SQLite file DSNs could leave the app tree** (audit 34, both runtimes).
  A `databases.named` / `databases.internal` file DSN was opened as written: a relative one
  resolved against the working directory, and nothing checked containment or links. So a cloned
  app that committed `cache.db -> ../secret.db` with `databases.named.cache = "cache.db"` read and
  wrote a database outside its tree wherever there was no kernel sandbox (`--no-sandbox`,
  degraded Linux, a cosmo APE on Windows / macOS / BSD). Such a DSN (scheme-less, `sqlite://`,
  `file://` or `duckdb://`, and a `$VAR` one once it is resolved) is now resolved against the app
  directory and must stay inside it. It may have no `..` component and no symbolic link below
  the app directory, and its leaf and `-wal` / `-shm` / `-journal` sidecars must be absent or
  regular files, the same rule as `db.open` (audit 29) and the implicit `data.db` (audit 25). An
  absolute path outside the app directory is refused. The kernel sandbox never granted one, so
  sandboxed deployments see no change. `:memory:`, network DSNs and the operator's `-d` are
  unaffected. The worker pool is handed the same checked absolute path, and a connection whose
  DSN no longer passes gets a DSN no backend takes, so `async` fails instead of falling back to
  the default database. Covered by `test_db_registry` and `tests/e2e_named_connections.sh`.

- **`time.now()` could lag the other clocks by a second on Linux.** It read `time()`, which
  glibc serves from the coarse clock, a few milliseconds behind `CLOCK_REALTIME`. Just after a
  second boundary it still named the previous second while `time.now_ms()` / `nowMs()` and
  SQLite's `'now'` named the new one, so a timestamp taken by one and compared with the other
  was off by one (a `jobs.reap` claim stamped two seconds ago read as one). `time.now()`,
  `time.date()` and `time.datetime()` now read `CLOCK_REALTIME`.

- **A Lua coroutine that yielded inside a transaction could be resumed by a later request**
  (audit 35). Waits refuse while a transaction is open, but a coroutine the app made and
  stored could `BEGIN`, write, `coroutine.yield()`, and be resumed from the next request:
  the stale-transaction guard had rolled the first writes back when the first request
  ended, so the rest of its statements autocommitted one by one and its `COMMIT`
  "succeeded". Such a coroutine can now be resumed, closed or called through
  `coroutine.wrap` only by the run that yielded it (a generator inside `db.batch` keeps
  working); from a later run the call raises. A coroutine that yields with no transaction
  open is unaffected. Covered by `test_lua` (`lua_audit35`).

- **A build that linked mbedTLS for a database without HTTP used none of it** (e.g.
  `make HL_ENABLE_HTTP=0 HL_ENABLE_POSTGRES=1`, or MySQL / Valkey). The mbedTLS crypto backends
  were compiled only under `HL_ENABLE_HTTP`, so that binary carried mbedTLS yet ran the
  fail-closed stubs: no AES-CTR or ChaCha20-Poly1305 (`crypto.aes256ctr` and the AEAD calls
  failed), no RSA / ECDSA sign or verify. Its `hull sbom` also left out mbedTLS and Keel, both
  linked. The Makefile now defines `HL_LINK_TLS` for C code whenever it links the TLS stack, and
  the backends and the SBOM entries test that. Builds with HTTP, and pure-compute builds, are
  unchanged.
- **`gpu.load(name)` compiled on the default device only**, in both runtimes: it took no
  options, so a shader from `shaders/` could not be dispatched on another device
  (`shader_not_found`). It now takes `{ device = N }` / `{ device: N }` as `gpu.compile` does.
- **JS `gpu.compile`, `gpu.bufferRead` and `gpu.textureRead` ignored `{ device }`**: a shader
  compiled on the default device only (a dispatch on another device failed `shader_not_found`),
  and both reads returned the default device's object of that name. They now take the device
  as their Lua twins do; a throwing getter fails the call. Found by the new runtime GPU tests
  (`lua_gpu` / `js_gpu`), which run both bindings over an in-memory backend on every runner.
- **Streaming-multipart routes had no header, buffer, part or total cap unless they set one
  (audit 34)**: such a route skips the server's `-b` body limit, and every multipart cap left
  unset was Keel's `0` = unlimited. A route that set only `max_part_size` (the documented
  pattern, and the photos example) let an unauthenticated client send a part header that
  never ends: it was buffered without bound and rescanned for its terminator on every chunk,
  holding a core at 100% and growing memory for the 30 s body deadline, per connection. Hull
  now fills every unset cap (`hl_cap_multipart_effective_config`, both runtimes and the
  in-process test harness): `max_headers_size` 16 KiB, `max_input_buffer` 1 MiB, `max_parts`
  1000, and `max_total_size` the server body limit (`-b`, 1 MB by default) raised to fit one
  `max_part_size` part. Unlimited is no longer offered; a route that needs more sets an
  explicit value (one taking several big files sets `max_total_size`).
- **A GPU dispatch or pipeline stage whose bindings did not match its shader aborted the
  process (audit 35)**: wgpu-native reports a bad bind group through its error callback but
  sends a `wgpuQueueSubmit` / `wgpuQueueWriteBuffer` / `wgpuQueueWriteTexture` error through
  a Rust panic that cannot unwind out of its C API ("fatal runtime error: failed to initiate
  panic, error 3, aborting"), so a `gpu.pipeline` stage passing one buffer more than its WGSL
  declares killed the whole Hull process. `hull build --with=gpu` / `HL_ENABLE_GPU` builds
  only. Every binding a `gpu.dispatch` / `gpu.pipeline` call makes (sync and async; uniforms
  at 0, then buffers, then textures) is now checked against the shader's
  `@group(0) @binding(N)` declarations, read from the WGSL at compile
  (`hl_gpu_wgsl_layout` / `hl_gpu_bindings_check`): count, index, kind (uniform / storage /
  sampled texture / sampler / storage texture) and a storage texture's format, refused as
  `binding_mismatch` before wgpu sees it. As defence in depth the wgpu backend never makes a
  queue call after an error was reported - an invalid bind group, layout, buffer, texture or
  command buffer is refused (`binding_mismatch` / `gpu_validation_error`) instead of
  submitted - and refuses the device limits Hull's own caps allow past before wgpu does:
  workgroup counts over `maxComputeWorkgroupsPerDimension` (`workgroups_exceed_limit`),
  uniforms over `maxUniformBufferBindingSize` (`uniforms_too_large`), a storage binding over
  `maxStorageBufferBindingSize` (`buffer_too_large`), a persistent buffer over
  `maxBufferSize` or a texture over `maxTextureDimension2D` (an invalid object that
  "succeeded", whose first write aborted), and a persistent buffer bound larger than it is
  (`buffer_size_mismatch`). A zero-size inline buffer is now made one word long. The
  `gpu_texture` example's shader now uses the sampler it declares (WGSL drops an unused one
  from the layout, so the example's dispatch was one of these aborts).
- **`gpu.texture(name, nil, { device = N })` / `gpu.texture(name, null, { device: N })`
  destroyed the texture on the default device**, and so did JS `gpu.buffer(name, null,
  { device: N })`: the destroy branch ran before `opts.device` was read. A multi-GPU app
  freed the wrong device's texture of that name and leaked the one it meant. Both runtimes now
  read `device` first (a throwing JS getter fails the call); Lua `gpu.buffer` was already right.

### Security - build and release (audit 30)

- **The release workflow no longer hands the platform signing key to a downloaded binary.**
  The `sign-platform-manifest` job fetched v0.1.2's `hull-linux-x86_64` with `curl`, with no
  hash pin or signature check, and ran it with `HULL_PLATFORM_KEY`: anyone able to replace that
  old release asset would have captured the platform private key on the next release. The job
  now builds hull from the tagged source (plain `make`, which needs no platform signature) and
  signs with that. Both signing keys are now scoped to the one step that uses them (not the job
  environment) and written to a private `mktemp -d` under `$RUNNER_TEMP`, removed on exit. See
  docs/release_signing.md "Signer binaries".
- **`make fetch-wgpu` / `fetch-duckdb` / `fetch-cosmocc` / `fetch-pwned-blocklist` download into
  a private directory.** They used fixed names in the shared `/tmp`, so on a multi-user host
  another account could pre-create the name as a symlink (curl then overwrote a file of the
  victim's) or swap the archive between the SHA-256 check and the unzip. Each now downloads,
  verifies and unpacks inside `mktemp -d "${TMPDIR:-/tmp}/hull-fetch.XXXXXX"`, removed on every
  exit path. `scripts/build_musl_platform.sh`'s default work dirs and
  `scripts/build_pwned_blocklist.sh`'s default input no longer name fixed `/tmp` paths either.

### Security - build and release (audit 31)

- **The Zig bundle's input is pinned.** `scripts/build_zig_bundle.sh` (release `build-zig`)
  downloaded `zig-<triple>-<ver>.tar.xz` from ziglang.org with no hash check, and the repacked
  `hull-zig-*.tar` was then signed into `hull.sha256`. It now verifies the tarball against a
  per-triple SHA-256 pin in `scripts/zig.sha256` before extracting and fails on a mismatch or a
  missing pin. CI's Zig installs read the same file (one source of truth). The pins match
  ziglang.org's `index.json`, and each tarball was checked against Zig's minisign key.
- **Least-privilege workflow tokens.** Every workflow now declares `permissions: contents: read`
  at the top (ci, dco, deploy-site, release and the manual 1 GiB bench had none, so they ran
  with the repository's default token permissions); the release publish job keeps its own
  `contents` / `id-token` / `attestations: write`. Every `actions/checkout` sets
  `persist-credentials: false` (no job pushes or authenticates git after checkout), so the token
  is not left in `.git/config` for later steps.
- **The musl release assets build in a digest-pinned Alpine.** `build-floor-musl` and
  `build-platform-musl` ran `alpine:3.20` by tag; they now run
  `alpine:3.20@sha256:<index digest>` (workflow-level `ALPINE_IMAGE`), so a re-pushed tag cannot
  change what the release-signed `hull-libc-musl-*.tar` / `hull-platform-musl-*.tar` are built
  from. (apk package versions are not pinned: Alpine drops superseded versions from its
  repositories, so a pin would break the release on the next security update.)
- **The browser E2E installs from a lockfile.** `tests/e2e_htmx_playwright.sh` ran
  `npm install` over caret ranges with no lockfile. The dependency set is now the committed
  `tests/playwright/package.json` + `package-lock.json` (exact versions and integrity hashes,
  playwright 1.61.1, @axe-core/playwright 4.13.0), installed with `npm ci --ignore-scripts`; the
  CI cache is keyed on the lockfile's hash.

### Security - vendored dependencies

- **Vendored mbedTLS 3.6.2 -> 3.6.7** (3.6 LTS; official release tarball, SHA-256 checked
  against the published `mbedtls-3.6.7-sha256sum.txt`). No Hull-local changes to mbedTLS; the
  trimmed `include/` + `library/` layout and `hull_config.h` are unchanged. The SBOM entry now
  carries the exact version (`3.6.7`, CPE `cpe:2.3:a:arm:mbed_tls:3.6.7`). Upstream security fixes
  in between that reach code Hull's `hull_config.h` compiles in (TLS 1.2 client + server,
  ECDHE-RSA / ECDHE-ECDSA, X.509, PEM, RSA, ECC, ChaCha20, CBC):
  - X.509: a malformed basicConstraints extension could parse an end-entity certificate as a CA
    (CVE-2026-49300); buffer underflow in `x509_inet_pton_ipv6()` (CVE-2026-25833).
  - TLS 1.2: extended-master-secret transcript-hash errors ignored (CVE-2026-50581); Finished
    message miscalculated after an allocation / hardware failure (CVE-2025-27810); the client
    accepted a ServerKeyExchange signed with an algorithm it had disallowed (CVE-2026-25834);
    `mbedtls_ssl_conf_sig_algs()` restrictions are not applied to the certificate chain, now
    documented (CVE-2026-54441).
  - A verifying TLS client that never called `mbedtls_ssl_set_hostname()` now fails the
    handshake (CVE-2025-27809). Keel's client and `shared/tls_client.c` already set the name
    (and fail closed when it does not take), so no Hull behaviour changes.
  - RSA: PKCS#1 v1.5 decryption timing side channel (Bleichenbacher; CVE-2026-50587); timing
    side channel in key / prime generation.
  - ECC / bignum: `mbedtls_ecdh_calc_secret()` buffer overflow (CVE-2026-35336); 1-byte overread
    parsing a malformed ECC public key (CVE-2026-50583); optimized-modp side channel
    (CVE-2026-54435); modular inversion / GCD timing side channel (CVE-2025-54764).
  - Ciphers: ChaCha20 32-bit block-counter wrap reused keystream (CVE-2026-50584); CBC-PKCS7
    padding timing side channels (CVE-2025-49087, CVE-2025-59438).
  - PEM: integer underflow parsing malformed encrypted PEM keys (CVE-2025-52497).
  - AES on x86/amd64: a thread-scheduling adversary could force the software AES / GCM fallback
    over AES-NI at startup and time it (CVE-2025-52496).
  - RNG: random state duplicated across `fork()` after `psa_crypto_init()`, now reseeded in the
    child (CVE-2026-25835).
  Fixed upstream in modules Hull does not compile in (TLS 1.3, DTLS, PSK, EC J-PAKE, session
  tickets, PKCS#7, LMS, FFDH, X.509 writing): CVE-2025-48965, CVE-2026-25832, CVE-2026-50640, CVE-2026-50713, CVE-2026-50586,
  CVE-2026-50588, CVE-2026-50579, CVE-2026-50585, CVE-2025-49600, CVE-2025-49601, CVE-2025-47917,
  the TLS 1.3 early-data and ECDHE-PSK overflow fixes, and the PKCS#7 weak-hash rejection.
- Hull's own mbedTLS translation units (`cap/crypto_*_mbedtls.c`, the TLS client and transport)
  are now compiled with `MBEDTLS_CONFIG_FILE=hull_config.h`, like the library and Keel; they
  were compiled against mbedTLS's default configuration, so the two halves could disagree on
  struct layouts. `MBEDTLS_HAVE_ASM` is left off under MemorySanitizer (3.6.3+ refuses it).

### Behaviour changes (security audits 24-28)

Audits 24-26 tightened stdlib inputs; some apps will see different output or a new error.
Audit 27 walked back the changes that broke ordinary calls (CSV column order, search paging) and
kept the rest. Check the list below before upgrading.

**Stdlib - output**
- **Template dot paths read own properties only.** `{{ user.name }}` reads a field the value
  itself holds: a JS getter defined on a class (its prototype), or a Lua table that gets the field
  through an `__index` metatable, now renders empty, and a function value renders nothing. Pass
  plain data (`{ name: user.name }`) to the template.
- **`search` snippets and highlights are HTML-escaped.** The indexed text in `snippet` /
  `highlight` is escaped and only your `before` / `after` / `ellipsis` markers are inserted as
  given, so render the field raw (`{{{ r.snippet }}}`); `{{ r.snippet }}` now escapes it twice.
- **CSV header order (`csv.encode` with `headers`).** Without `opts.columns`, the header is the
  union of every row's keys (a key missing from the first row no longer drops its column). JS
  keeps first-seen order - the first row's keys in their order, then each new key as a later row
  brings it - so `[{title, id, done}]` still gives `title,id,done` (audit 24 had sorted it,
  `done,id,title`; audit 27 restores the order). Lua sorts the keys by their text, as Lua tables
  have no key order. Pass `opts.columns` for a fixed order in both.

**Stdlib - inputs that used to fall back to a default now raise**
- `jobs.enqueue`: `throttle` that is not a finite number of seconds >= 0 (`false`, negative,
  NaN); `delay` / `at` / `run_at` that is not a finite number or numeric string (`false`,
  `"soon"`, infinity); `max_attempts` (`maxAttempts`) outside 1..10000 (0 dead-lettered the job
  before its first run). `nil` / JS `null` / `undefined` still mean "use the default", in
  `init`, `enqueue` and `cron` alike (JS `enqueue` / `init` threw on `null` until audit 27).
- `jobs.cleanup`: `before` that is not a finite unix timestamp; `older_than` (`olderThan`) that is
  not a finite number of seconds >= 0. `older_than = 0` deletes every terminal job in both
  runtimes (JS took 0 as unset and kept seven days until audit 27).
- `jobs.enqueue` / `jobs.cron`: `priority` that is not an integer in the INTEGER range (Lua
  `priority = false` used to mean 0; a JS string went into the column as text); `concurrency`
  that is not a whole number >= 0. `nil` / `null` still mean 0 / no cap.
- `inbox` and `idempotency` `ttl`: must be a whole number of seconds in 1..31622400 (366 days),
  so the expiry fits a 32-bit INTEGER column. Checked at `init` and on every call that takes one
  (`inbox.mark_processed`, `inbox.check_and_mark`, `idempotency.middleware`); a fraction or a
  longer ttl used to be accepted.
- `audit-log` `retain_days` (`retainDays`): must be a finite number in (0, 36500]. A non-number
  disabled pruning, and JS `null` / `false` computed a cutoff of "now" and deleted every row.
  Omit it (Lua `nil`, JS `undefined`) for the default 365.
- `attachment.init` `max_size` (`maxSize`): must be a finite number > 0, or `false` (JS also
  `null`) for unlimited. A non-number raised mid-upload, and a NaN disabled the cap.
- `totp.init`: `max_lockout_duration` (`maxLockoutDuration`) must be a finite number >= 0 (a
  string one disabled the lockout in JS and raised at the first failure in Lua), and
  `pending_ttl` (`pendingTtl`) a finite number or `false` (a string or NaN never expired a
  pending enrolment).

**Stdlib - clamped, not refused**
- **`search.query` paging clamps.** `limit` / `offset` accept a number or a numeric string
  (`req.query.offset`) and clamp to 1..1000 / 0..2147483647; anything else takes the default
  (20 / 0). Audit 26 raised on them, so `{ limit = 5000 }`, `{ limit = 0 }` or a query-string
  offset answered 500. `max_query_len` / `max_query_terms` still raise on a bad value.
- **Count options read numbers the way Lua's `tonumber` does in both runtimes** (jobs `limit` /
  `offset` / `batch`, outbox `flush` `limit`, search paging): JS `"Infinity"`, `"0b11"` and
  `"0o7"` now take the default instead of a clamped or parsed value. `outbox.flush({ limit = 0 })`
  processes one item in both runtimes (JS used to fall back to 50 before audit 24).

**Stdlib - other audit 27 fixes**
- `jobs` `throttle`, `cleanup`'s `before` / `older_than` and the attempt-history retention are
  rounded up to whole seconds, as `run_at` is: a fraction went to Postgres as a double, which it
  refuses for an INTEGER column.
- `attachment.init { max_size = false }` resets the per-upload cap to unlimited (JS: `null` or
  `false`); Lua had no way to lift a cap on re-init.
- `auth-flows` verify with `new_password` runs the pwned-password lookup before it reads the user
  and checks the link's address binding, as password-reset confirm does, so it never acts on a
  record that changed during the network wait.
- Lua `auth-flows` and `email` refuse an address that is not valid UTF-8, as the JS twins
  (whose strings cannot hold invalid bytes) effectively do.

**Stdlib - audit 28 fixes**
- **TOTP per-IP lockout counts each account's failures.** Audit 26 stopped a successful verify
  from clearing the IP's failure count (one IP could spread wrong codes over many accounts and
  reset its count with its own), so behind a proxy or NAT ordinary typos from every user added up
  to `max_failed_attempts_per_ip` and locked 2FA for everyone there. A success now takes back only
  that user's own failures from the IP's count; other accounts' failures still count toward the
  lockout. The per-account shares live in a new `_hull_totp_attempts_by_ip_user` table, created by
  `totp.init` like the others (nothing to migrate).
- JS `auth-flows` and `email` refuse an address with an unpaired UTF-16 surrogate: it has no
  UTF-8 form (QuickJS writes it as invalid bytes, which the Lua twins already refuse).
- `safe_url` percent-encodes a backslash (`%5C`): browsers read it as `/` in an http(s) URL, so a
  relative `/\evil.test` was the protocol-relative `//evil.test`.
- JS `jobs` duration options (`visibilityTimeout`, `reapInterval`, `throttle`, `olderThan`) read a
  string the way Lua's `tonumber` does: `"0b11"`, `"0o7"` and `"Infinity"` now throw, as in Lua.
- `hull dev --agent`'s discovery publish refuses a `.hull` it cannot inspect, as every other
  symlink check does.

**Stdlib - audit 29 fixes**
- **`auth-flows` login lockout locks at the threshold on MySQL.** The failed-login UPDATE
  incremented `failed_count` and then compared `failed_count + 1` with the limit; MySQL evaluates a
  single-table `SET` left to right, so it saw the new count and locked one attempt early (after
  `max_failed_logins - 1`, both the per-(account, IP) and the account-wide row). The new count and
  lock are now computed in the stdlib and written under `db.batch`, the same on every backend.
  "Not locked" is now stored as `0` rather than `NULL` (read the same way).
- **`jobs` keys are stored as strings and fit their column.** `dedup_key` / `concurrency_key`
  (`dedupKey` / `concurrencyKey`) were bound as given: on MySQL an integer key compared numerically
  with the `VARCHAR` column, so the dedup read-back could return another job's id. An integer is
  now its decimal string, any other non-string raises, and a key over 255 bytes raises instead of
  being truncated or failing in the backend. `ctx.step` names are held to 255 bytes and signal
  names (`ctx.wait_signal` / `waitSignal`, `jobs.signal`) to 200, which leaves room for the wait's
  memo prefix. JS counts UTF-8 bytes, as Lua does.
- Lua `csrf` answers 413 for a body with more than 256 form pairs (counted on every `&`, as JS
  splits), as JS and the documentation do; it stopped scanning quietly, reporting a later `_csrf`
  field as missing. An empty token header is no token, so the body field is read, as in JS.
- `auth.jwt_middleware` / `jwtMiddleware` read `Authorization` by one rule: the `Bearer` scheme in
  any case (RFC 7235), spaces / tabs around the token dropped, an empty token a 401. Lua took only
  `Bearer` / `bearer` and any whitespace, JS only `Bearer ` with one space.
- JS `totp` guards the whole lazy re-key after a successful verify, as Lua's `pcall` does: a throw
  from re-encrypting the secret turned a success whose code (or recovery code) was already spent
  into a 500.

**Runtime - audit 28 fixes**
- A built app without HTTP (the `app.main` runner) logs one escaped line per record, as the
  server does: it used log.c's default output, which printed a message's newline raw, and its
  records no longer carry the C `file:line`.
- Running as root, SQLite hands a new WAL / journal / shm file to the database file's owner again
  when no kernel sandbox is in force (`hull migrate`, `--no-sandbox`, macOS); only a pledged
  process keeps the creator as owner. A root `hull migrate` killed mid-run had left a root-owned
  hot journal the app's own user could not recover.
- SIGTERM no longer waits on a `worker.dispatch` job's SQL wait (`pg_sleep`, a lock wait, a silent
  server with `read_timeout=0`): while the worker pool is freed every bound SQL charge stops, as a
  `db.async` op's already did.

**Runtime (JS) - audit 28 fixes**
- **A JS `tui.run({ tickMs })` clock under 50 ms no longer dies on the instruction budget.**
  `tui.pollSync` re-armed only when one call waited 50 ms, so every idle tick of a 16 ms clock
  piled into one run. The idle time is now added up since the last re-arm and a new run starts
  once it reaches 50 ms (Lua re-arms every `tui.poll` resume). A `pollSync(0)` busy loop still
  never re-arms, and a hangup never does.
- **JS `gpu.bufferCopy` charges no more than the source holds.** An explicit `size` was charged
  as given, so `size: -1` tripped the budget (uncatchable) instead of failing with the catchable
  `out_of_bounds`; it now charges what Lua charges.
- **JS `WasmInstance.call` without `maxOutput` is clamped to the VM heap limit.** The instance's
  own default skipped the clamp, so an oversized output was copied off the heap before it was
  refused; the guest now fails `output_too_small` first, as in Lua.
- **An unchanged TUI frame writes nothing.** `flush` moved the cursor on every call even when no
  cell changed, so a `tickMs: 0` redraw loop flooded the terminal and, on one that read slowly,
  sat blocked in `write` where neither the run deadline nor the budget could stop it.

**Runtime - audit 29 fixes (caps / DB)**
- **App SQL cannot write SQLite's bookkeeping tables.** `UPDATE sqlite_sequence SET seq =
  9223372036854775807` (or an INSERT naming `_hull_jobs`) made every later AUTOINCREMENT insert
  into a `_hull_*` table fail `SQLITE_FULL` without the SQL naming one, and `DELETE FROM
  sqlite_sequence` made the `_hull_jobs` / `_hull_job_events` ids restart after a purge, so a jobs
  event subscriber whose cursor was past the reused ids missed events. INSERT / UPDATE of
  `sqlite_sequence` and `sqlite_stat*` in `main` / `temp` is refused, and so is an app DELETE of
  either (in any database, from a CTE, or from a trigger the app defines on its own table), as is
  `DROP TABLE sqlite_stat1`. The DELETEs SQLite runs itself stay legal - those of DROP TABLE / DROP
  INDEX, which follow the statement's own DROP callback, and of `ANALYZE <table>`, which precede
  its ANALYZE callback, so every app statement is now prepared through `hl_cap_db_prepare`, which
  refuses a statement that ends its prepare with a `sqlite_stat*` DELETE and no DROP / ANALYZE (a
  multi-statement script runs statement by statement through it, no longer through
  `sqlite3_exec`) - as does the rename of a sequence row an `ALTER TABLE ... RENAME` makes, and
  VACUUM's copy.
- **The agent's read-only SQL gate checks every pragma, ATTACH, DETACH and ANALYZE.** An
  argument-less `PRAGMA optimize` (which runs ANALYZE and writes) passed; so did `ATTACH ':memory:'`
  and DETACH. Bare pragmas pass only when they report a value (`user_version`, `page_count`, ...)
  or describe a table; the strict authorizer now stays installed through step and finalize, where
  SQLite re-prepares a statement whose schema changed.
- **MySQL implicit-commit classifier:** MariaDB's `ANALYZE SELECT / UPDATE / DELETE` (an EXPLAIN
  that runs the statement) commits nothing and is no longer resumed as DDL; only `ANALYZE
  [NO_WRITE_TO_BINLOG | LOCAL] TABLE` commits. `CREATE OR REPLACE TEMPORARY TABLE` is temporary.
- **Postgres: a trip on any frame of a lone COMMIT's reply reports the commit.** The audit-18
  exemption covered only a trip on CommandComplete; a trip on ParseComplete / BindComplete /
  NoData, or during the wait for the reply, dropped the connection with the transaction still
  open although the server committed. Once a COMMIT is sent whole, a stop finishes the reply in
  the bounded (2 s) finishing mode instead.
- **Postgres SCRAM:** the server nonce must extend the client's (an equal one was taken), and an
  iteration count below 4096 is refused unless the certificate was verified or
  `sslmode=disable` - over `prefer` / `require` a MITM could ask for `i=1` and brute-force the
  password from the proof. The PBKDF2 state and the derived keys are scrubbed on every path.
- **Postgres read buffer shrinks back** to 8 KiB after a frame over 1 MiB is consumed; a pooled
  connection that once read a big row kept up to ~1 GiB until it closed.
- **A `worker.dispatch` job's end-of-job ROLLBACK can be stopped.** It ran unbound, and an
  unbound charge never stops, so a Postgres / MySQL server silent under `read_timeout=0` pinned
  the pool thread and the SIGTERM join. It now runs under a cleanup budget that stops after 2 s or
  when the pool shuts down; a stopped rollback drops the connection.
- **`db.open` of a file DSN refuses a path through a symbolic link** - a directory component, the
  database file, or its `-wal` / `-shm` / `-journal` sidecar. Containment and the fs.write match
  were checked on the path, then SQLite opened it following links: a planted
  `data/x.db -> ../private/ref.db` opened a file fs.write would have refused.
- **Ed25519 verification refuses a non-canonical `S`.** TweetNaCl alone accepted `R || (S + L)`,
  a second valid encoding of one signature (malleability for anything keyed on signature bytes).
- **Valkey: `sslmode=require` with a password is refused** (use `verify-full`): require verifies
  no certificate, and the handshake sends `HELLO 3 AUTH <user> <password>` over it.
- **The TLS client refuses a verified handshake with no server name**, rather than skipping
  `set_hostname` and checking the chain only (defence in depth for CVE-2025-27809).
- **A WASM instance that grew its memory is not pooled.** Pooling went by the `heap_size` asked
  for, so a guest that grew to ~4 GiB was kept holding it (8 per module, outside the live-instance
  bounds); past its initial memory plus its heap it is now destroyed, on the zero-copy release
  too.

**Runtime - audit 28 fuzzing fixes** (five new libFuzzer harnesses: `fuzz_log_escape`,
`fuzz_http_guard`, `fuzz_sql_kw`, `fuzz_dsn_redact`, `fuzz_mysql_stmt`)
- A SQL `--` comment ends at a carriage return as well as a newline, as SQLite, Postgres and
  MySQL end it. The shared transaction-keyword reader ran it to the next `\n`, so
  `-- x\rCOMMIT` read as a comment where the server ran a COMMIT.
- DuckDB's dynamic-SQL refusal (`query(...)`, `query_table(...)`, `json_execute_serialized_sql`)
  reads past a quoted identifier one byte at a time: a quote inside a string or comment made it
  skip the call that followed.
- Audit-log URL redaction finds the userinfo `@` only inside the authority (before the first
  `/`, `?` or `#`): a password holding `?` or `#` was printed. A URL with an `@` past the
  authority is logged as `scheme://[redacted]`.
- Log escaping writes every control byte but tab (and DEL) as `\xNN`, not only CR / LF: an
  ESC sequence in app text rewrote what a terminal showed.
- A guest log message truncated to fit the log ends with `...` after a whole escape; it
  could cut one short (`a\x0...`). Found by the new `fuzz_wasm_log_escape`; `fuzz_migrate_name`
  covers the embedded-migration filter. The escaper moved to `cap/wasm_log.c`.

**Tooling / sandbox - audit 29 fixes**
- **The CA bundle gets no kernel sandbox grant.** The anchor is read into memory before the
  sandbox applies, but the resolved source was still unveiled read-only (and granted in the
  macOS Seatbelt profile) - including the embedded bundle's label `(embedded)`, a relative path
  that resolved against the working directory: a cloned app shipping a `(embedded) -> /` symlink
  widened the read grant to the whole filesystem. `hl_sandbox_apply` no longer takes a CA path.
- **`hull build` / `hull compute build` refuse inline assembly in a compute module.** The
  assembler's own macro language (`.macro` with `\()` concatenation) builds an `.incbin` at
  assembly time, past every scan of the preprocessed text, so the auto-rebuild could embed any
  file the developer can read. An `asm` / `__asm` / `__asm__` token outside a string literal now
  fails the build; a freestanding `hull_process` module has no use for it.
- The generated `app_registry.c` escapes `?` (`\077`) in entry names: it is compiled with
  `-std=c11`, where a file name holding the `??/` trigraph became a backslash that escaped the
  literal's closing quote.
- DuckDB's read-only `/proc`, `/sys` and `/etc/localtime` grants are made only when a linked
  backend claims the `duckdb://` scheme; a `--with=postgres` or `--with=mysql` app (any composed
  backend) got them too.

**Runtime (Lua) - audit 29 fixes**
- **Lua `print` in an app is a log record now (behaviour change).** It wrote its arguments
  straight to stderr, unescaped - a CR / LF / ESC in app text forged log or terminal lines - and
  charged nothing, so a loop of huge prints was free. It now writes one INFO record tagged
  `[app]` (`HH:MM:SS INFO  [app] ...`, like `log.info` and JS `console.log`), control bytes but
  tab escaped, each argument charged 1 unit per 8 bytes before the write. Scripts that parsed a
  bare `print` line from stderr should match past the prefix, or write to `ctx.stdout`. The
  tool VM (the CLI plugins) keeps the raw print.
- No wait and no `hull.async` task starts once the runtime is shutting down. A `__gc` finalizer
  run at teardown could start a task whose `hull.sleep` armed a timer on a loop that never runs
  again and tracked its ctx after the teardown sweep; every Lua wait (sleep, `http.fetch`,
  `db.async`, compute, gpu, ssh, smtp, `worker.dispatch`, `tui.poll`) now refuses then, and
  `hl_lua_free` marks the runtime shutting down before `lua_close` on every path.

**Runtime (JS) - audit 29 fixes**
- **`db.udf.register` / `unregister` refuse a `db.open()` connection.** Called with a `db.open`
  handle as `this` (`c.udf.register.call(d, ...)`), they registered a UDF on the dynamic handle,
  where `udf` is meant to be absent, and an options getter that closed it left the call using a
  freed handle. Both now throw a TypeError for such a `this`, and resolve the handle again after
  the last argument conversion.
- **GPU buffer data, uniforms and texture data take typed arrays and buffers as bytes.** Only an
  ArrayBuffer was taken as bytes: a `Float32Array` uploaded its text `"1,2,3"` and a WasmBuffer /
  MappedBuffer `"[object WasmBuffer]"`. Typed arrays, WasmBuffer, MappedBuffer and images are now
  bytes in `gpu.dispatch` / `gpu.pipeline` (sync and async) and inline textures; any other object
  is a TypeError. A string still uploads its text.
- **Compute inputs take typed arrays as bytes.** `compute.call` / `compute.async.call` /
  `WasmInstance.call` / its async call / `compute.stream` / `compute.buffer` (and
  `compute.segment` data) read a typed array's own bytes; any other object (a plain object, an
  array, a detached buffer) is a TypeError instead of its `toString`.
- **`ws.broadcast` sends an ArrayBuffer or typed array as bytes**, as `conn.sendBinary` does:
  relaying an `onMessage` ArrayBuffer sent `"[object ArrayBuffer]"`. Any other object is refused.
- **Route `opts.multipart` caps are read once, when the route is registered.** The app's object
  was kept and its getters read when the server wired the routes: one that threw left the cap at
  0 (Keel's "unlimited") with the exception pending. A getter that throws, or a cap that is not a
  non-negative number, now fails `app.post(...)` itself.
- `app.use` / `app.usePost` throw the app's own error when the method or pattern conversion
  throws, instead of a TypeError over it.
- `tui.async(fn)` logs an error `fn` throws (it was left pending), and re-raises a tripped
  instruction budget.
- **`gpu.async.dispatch` reads its options as `gpu.dispatch` does:** `output: false` means no
  read-back (it read buffer 0), `textures` / `outputTexture` are refused rather than ignored, and
  a buffer `name` is kept whatever its length (one over 63 bytes was dropped).
- **`gpu.async.pipeline` with more than one output** resolves to an array of ArrayBuffers in JS
  and a table of strings in Lua (`result`), as the sync form returns; it resolved to an empty
  buffer.
- **Async GPU read-backs and async compute outputs count toward the in-flight result total**
  (both runtimes): each is taken on the VM's `async_result_bytes`, under its heap limit, on the
  worker thread before the copy is made, and the op fails `result too large` past it - as
  `db.async` results and `worker.dispatch` returns already did (audit 23).
- `db.async` exec results, `gpu.devices()`, the multi-output `gpu.pipeline` array and the
  `smtp.send` result object fail with an exception when a value cannot be made, instead of
  returning a half-built object.
- `key.secretboxOpen` zeroes its plaintext scratch buffer before freeing it.

## [0.17.1] - 2026-10-18

Full PR list:
[GitHub release v0.17.1](https://github.com/artalis-io/hull/releases/tag/v0.17.1).

This release carries security audit round 17 (#758-#770). No public API was added or removed, but
some calls that used to pass silently now refuse or are charged to the instruction budget. Check
the list below before upgrading.

### Upgrade notes
- **Reinstall tool bundles once.** `hull tools install` now records which release a bundle came
  from, and `hull build` checks it against the running hull. A bundle installed by an earlier
  release (`zig`, the `libc-musl-<arch>` floors) fails that check: run `hull tools install <name>`
  again after upgrading.
- **A built binary reads nothing from disk beside it.** Templates and relative `require` /
  `import` modules that are not embedded in the binary are no longer read from its working
  directory (migrations and static files already worked this way). A built app's entry now
  resolves its relative requires against the embedded copies; before, they were silently read
  from the disk beside the binary. Development (`hull app.lua`, `hull dev`) is unchanged.

### Behaviour changes

**Runtime**
- **Middleware numeric returns mean the same in both runtimes.** The value is truncated toward
  zero and only its sign counts: 0 continues, positive stops, negative answers 500. `NaN`, `nil`
  and `undefined` continue. So Lua `1.5` now stops (it continued) and `2^32` stops in both (it
  wrapped to 0). A JS `valueOf` that throws answers 500 instead of continuing.
- **A `hull.async` task that trips the instruction limit while `hull._spawn` runs it inline now
  raises the trip in its spawner too.** Before, the spawner ran on until its own hook came round.

**Stdlib**
- **`validate` `min` / `max` on strings count code points in both runtimes.** Lua counted bytes,
  JS UTF-16 units. JS `validate` also reads only the data's own properties, not its prototype.
- **`etag` sends no ETag for an empty body, and never answers it 304.** Lua raised (a 500) and JS
  sent `ETag: null`.
- **`hull.jobs` / `hull:jobs` no longer export `_tick`, `_cron_next` / `_cronNext`,
  `_events_drain` / `_eventsDrain` or `_config`.** They wrote `_hull_*` rows with a caller-chosen
  clock. Drive jobs through the public API (`jobs.work`).
- **JS `http.fetch` & co fail when a header's getter or `toString` throws.** The header used to be
  skipped and the request sent.

**Database**
- **Postgres and MySQL replies are charged frame by frame** (1 unit plus 1 per 64 bytes), every
  frame type included, so a `LOOP RAISE NOTICE` stream or the rows of a 2nd+ result set stop at
  the run's limit. This also bounds `db.async` ops.
- **Postgres refuses `COPY ... TO STDOUT`** by dropping the connection.
- **The connection startup is charged.** Postgres startup frames are charged like reply frames,
  and a SCRAM login 16 units per round before the key derivation (the default 4096 rounds cost
  65536 units). The MySQL auth exchange takes at most 16 packets and charges each one.
- **MySQL refuses more parameters than placeholders** (`parameter count mismatch`), as SQLite and
  Postgres do. The surplus used to be dropped.
- **Valkey `scan` / `clear` charge every SCAN step** and stop at the run's limit.

**GPU**
- **Each device holds at most 1 GiB of GPU memory.** This covers persistent buffers and textures
  and the buffers, uniforms and inline textures a `gpu.dispatch` / `gpu.pipeline` creates for the
  call, sync or async; past it the call fails with `device_memory_limit`. The creates, uploads and
  inline buffers are charged 1 unit per 64 bytes.
- **A GPU read-back larger than the VM heap limit is refused** with `output_too_large`.

**Files, tar, mime, encoding**
- **`tar.parse` / `tar.extract` charge the whole input up front**, 1 unit per 64 bytes.
- **Content sniffing:** a window of nothing but whitespace has no type, and an SVG or HTML
  document after leading whitespace is sniffed as such (it came out `application/xml`).
- **JS `hull:encoding` codecs refuse an output larger than the heap limit** and charge input and
  output 1 unit per 8 bytes.

**Tooling**
- **Tool spawns never run a program from the working directory.** A bare tool name (`nm`,
  `clang`, ...) is resolved through absolute `PATH` entries only and refused when not found;
  `hull dev` re-runs hull by its own path. Before, an empty or `.` `PATH` entry let a repo's own
  `nm` or `hull` run during `hull build` / `hull dev`.
- **`hull verify` without `--developer-key` reports the app layer `VALID (self-consistent)`** and
  warns that the signer is not pinned. Exit status unchanged.
- **A `"$VAR"` `databases.internal` must be declared** in `env` or `secrets` before it is read,
  also under `hull test` and `hull agent`.
- **The audit log writes outbound URLs as scheme://host/path** (no userinfo, query or fragment).

### Fixes worth knowing
- **Shutdown no longer crashes when a Lua `__gc` finalizer uses a database connection.** The
  connection registry now outlives the runtime; a finalizer's `conn.query`, `db.default()`,
  `db.connect` or `db.open` is refused.
- **A JS handler resumed by `req.multipart()` that fails keeps the headers earlier middleware
  set** on its 500.
- **Lua binding lifetime:** a kv `scan` closed by a finalizer mid-call, an `image.encode` closed by
  its options' `__index`, and image / tar views closed during argument conversion no longer touch
  freed memory. `conn.data` set on a closed WebSocket no longer leaks.
- **A cache-sourced feature archive is copied, then verified**, and recorded in the release trust
  domain.

## [0.17.0] - 2026-10-16

Full PR list:
[GitHub release v0.17.0](https://github.com/artalis-io/hull/releases/tag/v0.17.0).

This release carries security audit rounds 14, 15 and 16, Keel v3.3.1, and fixes for the Windows
source build. No public API was removed, but some calls that used to succeed or pass silently now
raise, refuse, or rate-limit. Check the list below before upgrading.

### Behaviour changes

**Stdlib**
- **ttl options must be positive finite numbers.** This covers:
  - session `ttl` / `absolute_ttl`, and the per-call ttl of create / load / update;
  - idempotency init and middleware;
  - inbox init and mark / check;
  - totp `lockout_duration_per_ip`.

  A string ttl, `0` or a non-finite value now raises or throws in both runtimes. Before, JS
  concatenated a string onto the expiry and Lua coerced it. An invalid `absolute_ttl` now raises
  instead of switching the cap off with a warning; `false` still disables it.
- **Email change: the confirmation mail is rate-limited**, per recipient and per account. An
  over-limit request is answered with **429**. Before, the endpoint could be used to mail-bomb an
  address.
- **TOTP: new secrets are sealed bound to the user id.** Legacy unbound seals still open, and are
  re-sealed bound on the next verify or `rekey()`. The new option `allow_unbound_secrets`
  (default `true`) can turn the legacy fallback off once every secret has been re-sealed;
  `rekey_status` reports the remaining unbound count.
- **User ids such as `42.0` are accepted as the integer `42`** by the shared user-id helper.
- **The `_test` exports are gone** from inbox, totp and auth-flows. Test-only helpers now register
  with the stdlib-internal `hull._test_hooks` / `hull:_test_hooks`, which app code cannot import.

**Database**
- **`db.async` results are bounded.** A result larger than the submitting VM's heap limit (or
  256 MB) fails with `result too large`, and the copy is charged to the run's budget. On Postgres
  and MySQL an over-cap result now stops reading the reply and closes the connection.
- **`conn.wait_notify` raises on a backend without LISTEN/NOTIFY**, instead of taking a pool
  thread. Its timeout is clamped to 0..60 s.

**Files, blobs, tar**
- **Whole-object reads larger than the VM heap limit are refused before anything is allocated:**
  `fs.read`, `blob.get` and a blob reader's `read(n)`. `read(n)` is clamped to 16 MB. These reads
  are now also charged to the instruction budget, at 1 unit per 8 bytes.
- **`tar.create` / `tar.pack`** take at most 65536 entries and refuse an archive larger than the
  heap limit. `tar.extract` is now charged.
- **The tar reader refuses names it would read differently from `tar`:**
  - GNU long-name / long-link records (`L` / `K`);
  - a non-empty ustar name prefix;
  - pax records that set `path`, `linkpath`, `size` or `GNU.sparse.*`.

  Other pax headers (`x` / `g` / `X`, e.g. mtime or uid) are skipped and the archive is accepted.
  Tool bundles with paths over 100 bytes need `tar --format=ustar`.

**Compute (WASM)**
- **Persistent instances can no longer grow memory past their heap.** This applies to
  `compute.instance`, `compute.stream` and WASM-backed `db.udf`. `memory.grow` is capped at the
  module's initial pages plus `heap_size`, and a grow beyond that returns -1 in the guest. A module
  that relies on growing its memory needs a larger `heap_size`. A memory the module neither
  imports nor exports gets no growth.
- **A `compute.segment` over 1 GiB is refused** with `segment_too_large`. A failed add or replace
  leaves the old segments loaded.
- **`hull compute build` is stricter about what a module may read.** It refuses:
  - a dependency outside `compute/<name>/`;
  - an `#embed`;
  - an `incbin` or asm `.include`;
  - any directive left after preprocessing other than line markers and a short pragma allowlist,
    which also catches directives assembled by macros.

**WebSocket, SSE, shutdown**
- **SSE and WebSocket writes are charged to the instruction budget.** SSE `event` / `comment` cost
  1 unit per 8 bytes plus 1 per line. ws `send` / `send_binary`, `ws.broadcast` and the ws-client
  sends cost 1 unit per 8 bytes plus 1 per frame, per destination. The charge is taken before the
  write.
- **A WebSocket still open at shutdown gets no `on_close`.**
- **A Lua `ws.connect` during teardown raises.** This includes one called from a `__gc` finalizer.
  Before, it crashed the process.

**Keel v3.3.1**
- **SSE events go out as one HTTP chunk and one transport write each**, instead of three chunks per
  line. Output bytes are unchanged.
- **A second `end_stream` no longer emits another terminating chunk.**
- **HTTP/2 streams refuse the streaming entry points** instead of writing HTTP/1.1 framing.

### Fixes worth knowing
- **HTTPS shutdown no longer double-frees the server TLS context.** The context belongs to Keel
  once the server is initialised.
- **Shutdown and teardown order was corrected** for parked handlers, detached fetches, held
  WebSockets and app.main leftovers. Covered by `make e2e-teardown`.
- **Windows: `hull compute build` works again.** The tool sandbox now admits the clang that Hull
  itself resolves on `$PATH`.


## [0.16.0] - 2026-10-13

Not itemised here. Headline work: the `hull/net` byte stream (connect, TLS) and
the `hull/ssh` module (SSH transport, Ed25519 / ECDSA / RSA keys, exec channels,
SFTP, a known_hosts trust store, WebSocket tunnels), `hull.kv` encryption at
rest, `hull.encoding` as the one home for hex / base64 / base32, joined
concurrent work (`hull.async` tasks, `hull.gather`, `hull.map`),
`databases.internal`, a configurable `http.fetch` timeout, the per-run
wall-clock watchdog, and a signed manifest that names its release. Two breaking
changes: `hull.crypto` takes and returns bytes, with no hex anywhere, and JS has
one shape for checking untrusted input. Full PR list:
[GitHub release v0.16.0](https://github.com/artalis-io/hull/releases/tag/v0.16.0).

## [0.15.0] - 2026-09-20

Windows first-run developer experience. Installing Hull, scaffolding an app,
building it, and launching the result now works end to end on a clean Windows
box without knowing anything about PowerShell PATH refresh, Cosmopolitan
toolchain setup, APE filename conventions, Unix package managers, or Makefiles.

### Added

- **`hull doctor --fix`.** Installs the missing *Hull-managed* prerequisite
  doctor just reported - on a cosmo build, `hull tools install cosmocc`. It only
  ever runs a command doctor would have printed, through the ordinary
  `hull tools install` path (same Ed25519-signed-manifest trust chain, same
  `~/.hull/tools/` destination), never touches PATH / the registry / system
  directories, and never installs optional capabilities. Mutually exclusive with
  `--json`.
- **`hull build --keep-build-artifacts`.** Leaves cosmocc's debug sidecars beside
  the produced binary instead of relocating them (see below).
- **Host-aware output rendering** (`src/hull/shared/host.c`, exposed to the tool
  VM as `tool.host_os()` / `tool.exe_suffix()` / `tool.render_exec()`). One place
  owns the executable suffix a host requires and how a runnable command is
  spelled, instead of per-platform string literals scattered through the CLI.
- **`hull doctor --json`** gains `host_os`, `exe_suffix`, `build_compiler`,
  `build_compiler_required`, `fix_command`, and `ca_bundle.effective` /
  `ca_bundle.ok`.

### Changed

- **Keel upgraded to v3.0.0** (from the `3.0.0-rc.3`+3 pin). Hull inherits the
  release's headline server fix without any code change: an early final response
  is no longer destroyed by its own teardown. Previously a 413 / 431 / 415 / 500
  - or an auth rejection on a `multipart` route, which is a documented Hull
  pattern - left the request body unread, and closing a socket with unread
  received data makes TCP send RST, discarding the response the client should
  have seen. Keel now flushes the response, half-closes its send side, and drains
  inbound bytes asynchronously, bounded by `reject_drain_max_bytes` (64 KiB) and
  `reject_drain_timeout_ms` (500 ms); Hull leaves both at their defaults. Also
  picked up: `kl_async_complete` sends the response when `on_resume` leaves the
  connection processing, a connection pool no longer claims its old capacity
  after being freed, and several IOCP correctness fixes that matter on Windows.
  No API Hull uses changed - the only public removals are `max_align_t` from a
  header (so MSVC consumers can compile it) and the prerelease version macros.

- **`hull build` names the produced binary for the host that must run it.** The
  default output is now `app.com` on Windows (`app` on Linux/macOS, unchanged).
  Windows will not execute an extensionless file, so the APE previously written
  as `app` could not be started at all until it was manually renamed. An explicit
  `-o` / `--output` is still honoured verbatim.
- **A normal build leaves one obvious shippable executable in the app root.**
  cosmocc's debug sidecars (`<base>.com.dbg`, `<base>.aarch64.elf`) move to
  `<output dir>/.hull/build/`. The move happens after the post-link symbol
  verification and is non-fatal; signing, verification, and inspection all
  address the output path and are unaffected.
- **`hull build` prints how to start the binary**, spelled for the host
  (`./app` / `.\app.com`) - neither PowerShell nor a POSIX shell searches the
  current directory.
- **`hull doctor` gives platform-aware, actionable guidance.** It distinguishes
  required-and-missing from optional-and-absent from working-fallback, asks for
  the compiler *this* binary can actually link with (cosmocc on a cosmo build,
  cc/gcc/clang on a native one), recommends Hull's own toolchain bootstrap over
  an external package manager where one exists, names a Windows route for the
  optional WASM source toolchain, and presents composable features via
  `hull feature install` rather than a Makefile. `make ...` now appears only
  labelled as the developer/source-build route.
- **An absent system CA store is no longer rendered as a failure** when the
  embedded Mozilla bundle is present - that is the designed fallback and the
  normal state on Windows.
- **Default CLI output no longer exposes Hull's own C source coordinates.**
  `hull new` / `hull build` and friends previously printed lines like
  `INFO src/hull/sandbox_tool.c:243: [sandbox] tool mode applied`, because
  nothing configured the logger on the CLI path. Warnings and errors still
  print; `--verbose` restores every level plus `file:line`. `--verbose` and
  `--json` are now recognised after the subcommand as well as before it.
- **`install.ps1` updates the PATH of the session it runs in**, so `irm ... |
  iex` leaves `hull` immediately resolvable with no new terminal. When the
  installer cannot prove it reached the caller's shell (run from a file, where a
  same-process `.\install.ps1` is indistinguishable from a separate-process
  `powershell -File`), it prints the exact one-line command instead of advising
  a restart.
- Scaffolded `.gitignore` files now ignore the built binary (`/app`,
  `/app.com`) and Hull's per-project scratch directory (`/.hull/`).

### Fixed
- **A Windows toolchain path leaked into `package.sig`.** The compiler and
  linker vtables took the tool's name by splitting the invocation on `/` only,
  so a Windows-shaped path stayed whole. `hull build` then printed
  `compiling with C:\msys64\ucrt64\bin\gcc.exe` and recorded that absolute path
  as the `cc` field inside `package.sig` - a developer's directory layout baked
  into a build artifact, and a different recorded value on two machines with
  the same toolchain. The name is also matched against (`cosmocc`, `tcc` in
  `build.lua`), and a path matches nothing.

  Both now derive the name once, through a shared `hl_host_tool_name`:
  basename on either separator, minus a trailing `.com` / `.exe`, so
  `C:\tools\gcc.exe`, `/usr/bin/gcc` and a bare `gcc` all yield `gcc`. The
  spawn allowlist's inline copy of that rule (hull#471) now uses the same
  helper, leaving one implementation rather than two that must agree.

- **`hull doctor` could not find any compiler on Windows.** Its PATH search split
  on `:` and joined with `/`, which shreds the drive letters in a `;`-separated
  Windows PATH, so every probe reported "not found" regardless of what was
  installed. It now splits on the host separator and also tries the `.exe` /
  `.com` forms.
- **`hull doctor` reported a multi-arch build as `single-arch`.**
  `hl_build_get_platforms()` returned 0 whenever its optional out-parameter was
  NULL, which is how doctor called it. This is what made doctor's "single-arch"
  and `hull build`'s "dual-arch" look contradictory; both messages now also say
  which layer they describe (platform archives vs. the APE link).
- **`hull doctor` could report `hull build  ready` for a build that then failed
  at the link step** - a cosmo hull with a stray gcc on PATH. Readiness now
  requires the compiler that binary can actually link with, matching
  `hl_driver_resolve_native()`.
- **An app's own top-level logging no longer pollutes build output.**
  `hull build` executes the app entry to capture `app.manifest()` (it is a call,
  not static data, and it decides which feature archives get composed). That
  window is now explicitly marked: the app's log output is suppressed by default
  and labelled `[build-eval]` under `--verbose`. The window's existing bounds -
  the kernel sandbox, stripped dynamic-code loaders, no-op capability stubs,
  top-level only, once per process - are now documented at the call site.
- **An interrupted cosmocc build could not be resumed, only `make clean`ed.**
  cosmocc compiles every translation unit twice - `foo.o` beside
  `.aarch64/foo.o` - and pairs the archives that collect them the same way, but
  only the first of each pair is ever named as a make target. A build stopped
  part-way (Ctrl-C, or the Windows source-build watchdog killing a wedged cc1)
  therefore left a half-written pair that every later `make` skipped as up to
  date, and the build died at the fat link on a message that named the archive
  rather than the cause (`linker input missing concomitant
  vendor/keel/.aarch64/libkeel.a file`). A parse-time repair now removes a
  half-written pair so the ordinary rules rebuild both halves. This is also what
  makes the Windows source build's retry-after-stall work: it resumes from the
  objects already built, and one of those was the pair its own kill had broken.
- **`hull build`'s no-compiler hint pointed at a flag that no longer exists.** It
  advised "rebuild hull with `HL_ENABLE_TCC=1`", which was removed with the rest
  of the tcc toolchain, so following it could only fail. The hint now names a
  route that exists on the running binary, as doctor's do: a cosmo hull (the
  build that reaches Windows) is told to run `hull doctor --fix` or
  `hull tools install cosmocc`, since it can only link with cosmocc and Hull
  installs that itself; a native build is told to install gcc or clang or point
  at one with `--compiler=<path>`.
- **`hull doctor --tui` no longer reserves a row for embedded tcc.** `doctor.c`
  has emitted no `tcc_embedded` field since tcc was retired, so the row was
  unreachable.
- **No toolchain on PATH was findable on Windows.** `hl_host_find_in_path` -
  the resolver introduced to fix exactly this - inferred the list separator
  from the host and split on `;`. But a Cosmopolitan APE, the only Hull build
  that runs on Windows, is handed a POSIX-shaped PATH by its own runtime
  (measured on Windows 11: `/C/Users/...:/C/Program Files (x86)/...`), and an
  MSYS2 or Git-Bash shell exports the same shape, so the whole list collapsed
  into one nonsense component and every probe reported "not found" however much
  was installed. The separator is now taken from the list (`;` when one is
  present, or a single drive-prefixed entry; `:` otherwise) and each hit is
  composed with its own component's separator, so a POSIX-shaped entry stays
  POSIX-shaped. On a POSIX host both rules are exact no-ops. Measured on this
  machine: `hull doctor` went from reporting no compilers to resolving the
  `cc.exe` that had been on PATH all along.
- **`hull doctor` and `hull tools list` could disagree about the same tool.**
  `hl_tools_lookup_path`'s PATH step kept a second, private walker that split
  on `:` and joined with `/` - the copy hull#459 replaced in doctor, left
  behind here - so the two surfaces used different rules and neither tried the
  `.exe` / `.com` forms. It now delegates to the shared resolver, leaving one
  PATH walker in the tree.
- **`hull build --compiler=<name>` failed on Windows for a compiler that was
  installed.** Selection spawned the bare name and left the search to exec,
  which does not search the PATH Windows hands an APE. A bare name is now
  resolved by Hull first (`hl_driver_resolve_name`), falling through to the
  bare name on a miss so exec still gets its turn and POSIX behaviour is
  unchanged. The same resolution now applies to `--linker=<name>` and to the
  automatic cc / gcc / clang / cosmocc probes.
- **cosmocc could not be driven from a shell whose `$HOME` differed from the
  install's.** cosmocc ships a `#!/bin/sh` driver that Windows cannot execute
  directly, so Hull routes it through the busybox in the same bundle - but
  looked for that busybox only under `$HOME`. Under MSYS2 `$HOME` is
  `/home/<user>` (`C:\msys64\home\<user>`) while `hull tools install cosmocc`
  from PowerShell installs under `C:\Users\<user>`, so a perfectly good busybox
  sitting next to the resolved cosmocc was missed and no compile could start.
  It is now looked for beside the driver first, with the `$HOME` locations as
  fallbacks.
- **Running a lint gate deleted your build.** The build-fingerprint purge and
  the fat-cosmo pair repair are parse-time `$(shell)` hooks, so they fire on
  *any* `make` invocation whose configuration differs from the last build - and
  a gate is normally run without the flags the tree was built with. Measured:
  after `make CC=cosmocc HL_OPT=-O0 HL_ENABLE_WASM=0`, a plain
  `make check-keel-flags` removed 429 objects and `build/hull`. `make -n` did
  the same, because `-n` does not suppress parsing. Both hooks are now skipped
  when the tree must not change: under `-n`, and for goals that build nothing
  (`lint`, `help`, and every `check-%` except `check-hardening`, which depends
  on `build/hull` and so genuinely does build). New gate
  `make check-dry-run-inert` pins it, exercising the MAKEFLAGS detection - the
  fragile part, where a naive `findstring n` reads `--no-print-directory` as a
  dry run - in a temp directory where nothing can be lost.
- **`check-keel-flags` reported six failures on any machine that had built
  Hull.** It dry-ran `make -n vendor/keel/libkeel.a` and read the compile
  lines, but that archive's only prerequisites are Hull's mbedTLS objects, so
  once it exists make answers "up to date", never enters Keel's sub-make and
  emits no compile lines at all. The gate then reported "no Keel compile lines
  found (recipe changed?)", which reads as a regression in the thing being
  gated rather than as the gate mis-firing. It now asks with `-B` what the
  commands *would* be, which is the actual question.
- **`check-keel-flags` asserted LTO propagation on toolchains that cannot do
  LTO.** Hull's own `HL_LTO_CFLAG` comes from a compiler probe and stays empty
  when neither `-flto=thin` nor `-flto` works, so there was no flag to
  propagate and the gate was testing the probe. It now skips that
  configuration, mirroring what it already did for CFI, and the negative
  self-test skips its matching probe for the same reason (that probe is
  observable only through the LTO configuration).
- **`make platform-cosmo` built a corrupt aarch64 platform archive on Windows.**
  Keel picks per-platform translation units (`socket_posix.c` vs
  `socket_winsock.c`, `platform_posix.c` vs `platform_win.c`, and four more) and
  its `clean` removes the set for the configuration it was *parsed* with. Hull
  invoked that clean without passing `CC`, so on Windows - where Keel sets
  `WINDOWS := 1` from `uname` - it deleted the Windows objects and left every
  POSIX object a cosmo build had made. Measured under MSYS2:
  `make -n clean` names 17 win objects and 0 posix; `make -n clean
  CC=x86_64-unknown-cosmo-cc` names the 6 posix ones.

  The aarch64 pass then found `platform_posix.o`, `socket_posix.o`,
  `udp_cmsg.o` and three siblings already present and up to date, and archived
  those **x86_64** objects into the aarch64 library. Every `hull build` against
  it then died in the app link with `ld.bfd: i386:x86-64 architecture of input
  file ... is incompatible with aarch64 output` - naming binutils rather than
  the stale object. Each keel clean is now given the same `CC`/`AR` as the build
  whose objects it removes, and asserts that no object survived it; `make clean`
  passes its own `CC` through for the same reason. On Linux both configurations
  select the same POSIX set, so this worked there by coincidence.

  The sweep also covers `.aarch64/` residue under `integrations/`, which Keel's
  own clean does not reach (it sweeps `src/`, `src/protocols/*/` and
  `vendor/llhttp/`) - found by the new assertion on its first run.

### Security

- **Hull announced a kernel sandbox on Windows that was not there.** A
  Cosmopolitan APE is the only Hull build that reaches Windows, and
  `sb_supported()` returned true for every cosmo host unconditionally - so
  startup logged `[sandbox] phase 1 pledge applied (exec/proc/fork blocked)`
  and `[sandbox] applied (... pledge: stdio rpath wpath cpath flock fattr
  inet)`, which a reader can only take as "this process is confined". It was
  not. Cosmopolitan's `pledge()`/`unveil()` enforce only where the host gives
  them a mechanism (seccomp-bpf plus Landlock on Linux, the native syscalls on
  OpenBSD); everywhere else both return 0 and do nothing. Measured with cosmocc
  4.0.2 on Windows 11: `pledge("stdio", NULL)` returns 0 and a following
  `socket(AF_INET, SOCK_STREAM, 0)` succeeds, though `stdio` grants no `inet`.
  The same false claim covered a cosmo APE on macOS and the BSDs, where the
  cosmo branch is selected ahead of the `__APPLE__` one and Seatbelt is never
  reached.

  `sb_supported()` is now true only on the hosts that enforce, and any other
  host emits one warning naming what is and is not protecting it:

  ```
  [sandbox] NO kernel sandbox on this host: syscall and filesystem
  confinement, and W^X, are not enforced. Hull's capability layer
  (manifest fs / env / hosts) is the only boundary.
  ```

  Startup is **not** refused there. W^X normally fails closed without a kernel
  sandbox, but that rule exists for a backend that is incomplete - Linux
  without Landlock, which still refuses unless `--allow-degraded-sandbox`. On a
  host with no backend at all there is no partial sandbox to opt into and no
  setting that would produce one, so demanding a flag on every run would add
  friction without offering an actionable decision. Behaviour on Linux, macOS
  (native) and OpenBSD is unchanged.

- **`hull doctor` reports the sandbox.** A new `Sandbox` section says whether
  pledge/unveil are enforcing on THIS host, or that the capability layer is the
  only boundary - the fallback state, not a failure, so the exit status is
  unaffected. `--json` carries `kernel_sandbox`. Whether a backend exists is a
  host fact rather than a build one for the cosmo binary, so it could not be
  read off the build before.

## [0.14.0] - 2026-08-27

Windows stabilization. A produced Cosmopolitan APE web app now serves on Windows
(and every host); manifest extraction gains project-rooted local-module
resolution with hardened security; `hull update` self-replaces safely on a
locked Windows executable; and the tool-resolution surfaces (`doctor` /
`tools list` / `agent tools`) agree. Several fixes are security-relevant.

### Upgrade notes (Windows)

- **One-time manual step to reach 0.14.0 on Windows.** The Windows self-update
  fix ships *in* 0.14.0, so a 0.13.0 binary cannot install it: 0.13.0's updater
  tries to overwrite the running `.exe` in place, which Windows refuses, and it
  fails with an `atomic_write: rename ... failed` error, leaving the old binary
  intact. To move from 0.13.0 to 0.14.0 on Windows, **download `hull-cosmo` from
  the 0.14.0 release and replace your `hull` executable manually while Hull is
  not running** (close any running instance first). From 0.14.0 onward `hull
  update` self-updates normally on Windows via the deferred rename-aside swap.
  macOS and Linux are unaffected (their atomic-rename self-update already
  works). (#429)

### Added

- **Unified tool resolution.** `hull tools list`, `hull agent tools`, and
  `hull doctor` now report tool install/resolution through one shared resolver,
  so they agree on whether a tool is a hull-managed install, where it resolves
  (managed / beside hull / on `PATH`), and its accurate on-disk size - recursive
  for a directory bundle. (#428)

### Changed

- **Produced Cosmopolitan APE web apps serve on Windows (and every host).** A
  `hull build` of a cosmo web app previously linked the strong server entry but
  a *weak* route-wiring stub, so the app started and exited without listening.
  The per-runtime HTTP bridge is now force-anchored at compose, with a post-link
  verification. (#422)
- **`hull tools list` / `hull agent tools`** now surface a system/`PATH`- or
  sibling-resolved tool (not only `~/.hull/tools`) and report accurate bundle
  sizes; the prior behavior reported every directory-bundle tool (cosmocc, zig,
  the musl floors) as not-installed with size 0. (#428)
- **`hull tools install cosmocc`** on a native hull now fails fast (before any
  network round-trip) with a clear message that cosmocc is the cosmo/APE
  toolchain for Windows app builds, installed from the cosmo `hull`. (#428)

### Fixed

- **One project-rooted local-module resolution rule** across dev, test, manifest
  extraction, and built binaries (Lua + JS): a nested `require`/`import` resolves
  relative to the requiring module and fails closed on escape past the app root.
  A manifest-extraction failure that controls feature composition is now fatal
  rather than silently building with defaults. (#423)
- **Non-admin Windows cosmocc extraction.** Archive links prefer a validated
  hardlink (Windows can't create symlinks without elevation / Developer Mode),
  copying only from a verified regular target inside the extraction root; the
  trimmed bundle's producer fails on any dangling member, so an incomplete
  toolchain is never shipped. (#425)
- **JS manifest extraction is fatal on a deferred top-level throw or failed
  import** (parity with Lua), via a bounded, fail-closed settle so a runaway
  microtask or a never-resolving top-level await can neither hang the build nor
  silently mis-compose it. A permissive, non-thenable lenient stub lets a
  feature-module import during extraction still reach `app.manifest()`. (#426)
- **`hull update` on Windows.** A running `.exe` can't be overwritten in place,
  so self-update now falls back to a deferred rename-aside swap (`<self>.old`)
  with rollback on failure and a next-startup sweep of the aside copy; the POSIX
  atomic-rename path is unchanged. (#429)

### Security

- **Module loading is descriptor-relative and symlink-contained to the app
  root** - the shared virtual-root resolver (`openat2` / `RESOLVE_IN_ROOT` with a
  held-fd userspace fallback), replacing a realpath-then-open check: no TOCTOU,
  and a module symlink cannot escape the app root. (#423)
- **Dynamic code evaluation is removed from the manifest-extraction window** -
  `load` / `loadfile` / `loadstring` / `dofile` (Lua) and `eval` / `Function`
  (JS) are unavailable while extracting a manifest and cannot be recovered after
  importing an approved helper. (#423)

### Known issues

- A `hull build` of an app that schedules a self-referential-closure infinite
  microtask can intermittently abort in QuickJS's teardown GC (no binary is
  produced; loader liveness and the manifest outcome are unaffected). Tracked in
  #427; the preferred fix is subprocess-isolated extraction, post-0.14.0.

## [0.13.0] - 2026-08-08

Stdlib maturation: five new plumbing modules, a house style guide that codifies
the stdlib error convention, and a sweep of cross-runtime (Lua/JS) drift fixes -
several security-relevant - each now guarded by a byte-for-byte parity or
interop test so the two runtimes cannot silently diverge again.

### Added

- **`hull/cache`** - in-memory key/value cache with TTL and get-or-compute
  memoization: `cache.fetch(key, ttl, fn)` / `get` / `set` / `has` / `delete` /
  `clear` / `size`, plus `cache.new(opts)` for an isolated instance. Bounded
  (LRU eviction at a `max_entries` cap), lazily expiring, process-local; stores
  any value with no serialization.
- **`hull/config`** - typed configuration over the env capability:
  `config.get(name, { type, default, required })` / `config.require`, with
  `string` / `number` / `integer` / `boolean` coercion that throws on a missing
  required value or an uncoercible one. `config.load_dotenv([path])` loads a
  `.env` behind two independent gates - the `fs` capability for the file AND the
  `manifest.env` allowlist per key - so `.env` can never widen what config
  exposes beyond the manifest.
- **`hull/uuid`** - RFC 9562 UUID v4 (random) and v7 (time-ordered, lexically
  sortable - good for database primary keys).
- **`hull/retry`** - generic retry-with-backoff for any fallible operation:
  `retry.run(fn, opts)` + `retry.backoff`. `fn` is arbitrary (HTTP, WASM/GPU
  compute, DB, a plain function); it retries on a thrown error or a
  `retry_on`-flagged result, with exponential backoff and optional jitter.
- **`hull/logx`** - contextual logging over `hull/log`: `logx.with({fields})`
  returns a child logger that appends the bound fields (logfmt) to every line;
  children compose via `.with()`.
- **`env.allowed(name)`** capability - reports manifest env-allowlist membership
  (membership only, never a value), letting code distinguish "declared but
  unset" from "not declared". Used by `hull/config`'s `.env` loader.
- **House style guide** (`docs/stdlib_style.md`) codifying the stdlib error
  convention (failure throws with a stable `.code`; absence is a value;
  validators return data), naming rules, footguns, and the DRY/parity policy.
- **Shared internal helpers** so load-bearing logic lives in exactly one place
  per runtime: `hull.crypto._hex` (raw-byte hex), `hull.web._request` (client-IP
  under a `trust_proxy` policy), and `hull.web._logfmt` (logfmt value formatting,
  shared by the logger middleware and `logx`).
- **Cross-runtime parity / interop test guards** - byte-for-byte Lua/JS e2e
  tests for hex, client-IP, template escaping, `validate`, `config`, `uuid`,
  `cache`, `ratelimit`, `logx`, the option-name aliases, csrf cookie-fallback,
  and `email` error codes, plus a jwt / envelope / csrf mint-in-one-runtime,
  verify-in-the-other interop suite.

### Changed

- **`email.send` throws a coded error** (`invalid_argument` /
  `unknown_provider` / `delivery_failed`) instead of returning
  `{ ok = false, error }`, and returns `true` on success - aligning it with the
  stdlib throw-on-failure convention. **Breaking:** callers must `pcall` /
  try-catch. The JS side also gained the `from`/`to` address validation the Lua
  side already had.
- **Option-name reconciliation.** Modules configured side by side now share one
  canonical option name, with the old spelling kept as a back-compat alias: the
  session cookie is **`name`** (was `cookie_name` in `auth.*`), the auth HMAC
  key is **`secret`** (was `state_secret` in `oauth` / `auth-flows`), and the
  CSRF token lifetime is **`ttl`** (was `max_age`). `cookie.max_age` /
  `cors.max_age` keep `max_age` (a real HTTP `Max-Age`).
- **`ratelimit`** now backs its per-key bucket store with a bounded `hull/cache`
  instance (dropping the hand-rolled sweep + cap). Core rate-limiting is
  unchanged; at the memory cap a new key is now admitted by evicting the
  least-recently-used idle bucket instead of being rejected, so a unique-key
  flood can no longer 429 a genuine new client.
- **`jwt.sign` / `jwt.verify` throw on precondition failures** (missing
  payload/secret, missing verification key) rather than returning a
  `(nil, err)` tuple; an invalid-but-well-formed token still returns nil.
- **`validate`'s email check is stricter and identical across runtimes** (length
  cap, rejects `..` and edge dots, requires a letter TLD).
- **`csrf`** gained a session-id cookie fallback plus `name` / `require_session`
  options, bringing the Lua behavior in line with JS; `session.create` /
  `load` / `update` honor a per-call `ttl = 0` (immediate expiry) in Lua too.
- The htmx widget tier is repositioned in the docs as an optional, opinionated
  component pack, distinct from the frontend-agnostic core (`hull/web/htmx`).

### Fixed

- **jwt HS256 tokens are now interoperable across runtimes (security).** The JS
  side base64url-encoded the signature via a byte-string, UTF-8-inflating every
  byte >= 0x80, so a JS-Hull could not verify a Lua-Hull HS256 JWT (and
  vice-versa). It now encodes the raw digest bytes directly.
- **`logx` / logger log-injection escaping (security).** `logx` escaped only
  `"`; both now share `hull.web._logfmt`, which escapes `\` / CR / LF / `"` (a
  field containing a newline could otherwise forge a second log line), and a
  latent Lua/JS quoting divergence in the logger middleware is fixed too.
- **Template XSS drift (security)** between the Lua and JS engines - a backtick
  and the `json` filter's `<` were left unescaped on the Lua side.
- **`csrf` JS module resolution** - a JS app declaring only
  `hull/web/middleware/csrf` now resolves its `hull/web/cookie` dependency.
- Three Lua-only convention/footgun bugs where the JS sibling was already
  correct (a `csv.parse` doc, the `cookie.secure` doc default, and
  `idempotency`'s `ttl = 0` handling).

## [0.12.0] - 2026-08-07

`hull/jobs@1` grows a nervous system. On top of 0.11.0's durable queue and
workflows, this release adds a durable, subscribable **fleet-wide event log**, a
**strict** (hard-cap) per-key concurrency mode alongside the existing soft
limiter, and **low-latency worker wakeup** over PostgreSQL LISTEN/NOTIFY so a
newly enqueued job is picked up in milliseconds instead of at the next poll.
Every new surface runs unchanged on SQLite, PostgreSQL, and MySQL, at full
Lua/JS parity, and is exercised against real Postgres 16 and MySQL 8 in CI.

### Added

- **Durable fleet-wide events.** `jobs.init({ events = true })` records every job
  lifecycle transition (completed / retried / dead / cancelled / ...) into a
  durable `_hull_job_events` log. `jobs.events(opts)` tails it newest-first
  (filter by `since` / `types` / `limit`) for a dashboard or ad-hoc inspection;
  `jobs.subscribe(name, handler, opts)` / `jobs.unsubscribe(name)` register
  durable named subscriptions with **at-least-once** delivery and a durable
  cursor - a crash between a handler succeeding and the cursor advancing
  re-delivers, so handlers must be idempotent, the same contract as a job
  handler.
- **Strict per-key concurrency.** `enqueue({ concurrency_key, concurrency,
  concurrency_strict = true })` enforces the per-key cap with a hard,
  counter-backed gate that never lets an over-limit job run - complementing
  0.11.0's soft claim-then-reconcile limiter (which favors throughput by letting
  a claimed over-limit job yield and requeue). Pick strict for a hard external
  quota, soft for maximum drain.
- **`conn.wait_notify` (db capability).** A new primitive - `conn.wait_notify`
  (Lua) / `conn.waitNotify` (JS) - that blocks until a `NOTIFY` arrives on a
  channel, backed by a LISTEN/NOTIFY consumer path added to the pure-C PostgreSQL
  wire client. This is the plumbing under the low-latency wakeup below, and is
  usable directly for any app-level pub/sub over a Postgres connection.
- **`examples/workflows`** - a runnable durable workflow-as-code example wired to
  the jobs observability surface.

### Changed

- **Low-latency job wakeup (PostgreSQL LISTEN/NOTIFY).** Workers and durable
  subscriptions on a Postgres backend now wake within milliseconds of a new job
  or event via LISTEN/NOTIFY instead of waiting out the poll interval; a dropped
  LISTEN connection reconnects transparently. SQLite and MySQL keep the poll
  loop. Pure latency win - claim semantics and at-least-once delivery are
  unchanged.
- **`db.exec` returns the affected-row count on PostgreSQL**, matching SQLite and
  MySQL, so an `UPDATE` / `DELETE` reports rows changed uniformly across all
  three backends.

### Fixed

- Hardening pass over the new LISTEN/NOTIFY surface (Low-severity findings from a
  code audit of the events consumer + reconnect path).

## [0.11.0] - 2026-08-06

`hull/jobs@1`: a durable, DB-backed background job queue. Enqueue a unit of work
and process it later with retries, exponential backoff, and a dead-letter path.
It runs unchanged on SQLite, PostgreSQL, or MySQL through the `hull/db`
capability, and `jobs.enqueue` is a plain `INSERT`, so a job commits atomically
with the business row inside the same `db.batch()` (no external broker, no
lost-job window). The module grows from a simple queue all the way to durable
**workflow-as-code** with signals, sagas, and deterministic replay, plus a
DB-derived observability surface. Both runtimes (Lua + JS) at full parity.

### Added

- **`hull/jobs@1` durable job queue.** `jobs.init` / `jobs.enqueue` /
  `jobs.handler` / `jobs.work`; at-least-once delivery with idempotent handlers;
  a concurrency-safe atomic claim (`SKIP LOCKED` on PostgreSQL/MySQL, single-
  writer-serialized on SQLite, with a `FOR UPDATE` fallback for older servers);
  retries with exponential backoff, a `dead` dead-letter status, and a
  visibility-timeout reaper. Enqueue options: `delay` / `at` / `run_at`,
  `priority`, named `queue`, `dedup_key` (idempotent enqueue), `throttle`,
  `max_attempts`.
- **Two execution models, one claim.** An in-process `app.every` poller and a
  dedicated `hull jobs worker` process share the same claim. `run_worker` adds
  intra-process `concurrency = N` (N in-flight handlers) and multi-queue draining
  via `opts.queues` (a **list** for strict priority, a **map** for weighted
  fairness).
- **Ops surface:** `jobs.stats`, `jobs.get`, `jobs.dead`, `jobs.retry`,
  `jobs.cancel`, `jobs.cleanup`, `jobs.heartbeat` (claim-token lock extension for
  long jobs), `jobs.pause` / `jobs.resume` / `jobs.purge` (durable, fleet-wide
  queue control).
- **Durable cron.** `jobs.cron(name, spec, data, opts)` / `jobs.uncron` - 5-field
  UTC schedules in the DB, fired exactly once across the fleet via compare-and-
  set; missed ticks advance to the next occurrence. Fixed-offset `opts.tz`.
- **Fleet-wide rate limiting.** `jobs.limit(queue, { rate, per })` - a shared DB
  counter so K workers share one budget (claim-then-reconcile, nothing dropped).
- **Workflows (job dependencies).** `enqueue({ depends_on = {...} })` - a job
  starts `blocked` and unblocks when its dependencies complete; each dependency's
  return value is injected as `job.deps`. A dead dependency cascade-fails the
  dependent unless `on_dep_failure = "run"`.
- **Result backend + more.** `jobs.result(id)` / `jobs.await(id, { timeout })`
  (yielding wait for a job's value); `jobs.enqueue_many` (bulk); lifecycle hooks
  `jobs.on("completed" | "retried" | "dead", fn)`; `jobs.progress`.
- **Durable workflows (workflow-as-code).** `jobs.workflow(name, fn)` /
  `jobs.start` - a workflow instance IS a job, so it inherits claim / reaper /
  retry / worker / result. Inside the body: `ctx.step(name, fn)` (memoized, so a
  crash or retry resumes past completed steps), `ctx.sleep` (durable timer),
  `ctx.wait_signal` + `jobs.signal` (durable signals with a new non-terminal
  `waiting` status), saga compensation (`ctx.step(name, fn, { compensate })`,
  run in reverse on terminal failure), and the deterministic-replay primitives
  `ctx.now` / `ctx.random` / `ctx.uuid` (memoized, byte-identical across
  replays). `jobs.workflow_status(id)` for DB-derived introspection.
- **Workflow versioning (`ctx.patched`).** Temporal-style patching so a changed
  workflow definition keeps in-flight instances correct: an instance already past
  a patch point keeps the old branch, a new one adopts the patch. Derived from
  the durable step store, no schema change.
- **Soft per-key concurrency.** `enqueue({ concurrency_key, concurrency })` caps
  how many jobs sharing a key run at once, fleet-wide (claim-then-reconcile;
  released over-limit claims keep their full retry budget).
- **Observability.** `jobs.metrics()` - DB-derived, fleet-correct gauges
  (pending / running / waiting / blocked / dead, oldest-pending age) plus, with
  opt-in attempt history (`jobs.init({ history = true })`), latency percentiles
  (wait/run p50/p95/p99) and throughput. `jobs.history(id)` timeline; W3C trace
  propagation (`enqueue({ trace })` → `job.trace` / `ctx.trace`, carried to child
  jobs).

### Fixed

- **TLS teardown crash on long-lived connections.** `hl_tls_client_handshake`
  passed a stack-local `KlAllocator` by address, but Keel's `KlTls` captures the
  allocator by pointer and frees through it at destroy - a dangling read that
  crashed (SIGSEGV) when a long-lived TLS connection (e.g. a `hull/db` PostgreSQL
  or MySQL registry connection) was torn down. Now uses a `pthread_once`-initialized
  static allocator (handshakes run on `db.async` worker threads, so the init is
  thread-safe and TSan-clean).

## [0.10.1] - 2026-08-05

### Fixed

- **`tar` extraction** wrongly rejected a symlink whose `..`-containing target
  still resolved *within* the extraction root, which broke `hull tools install
  cosmocc`; the traversal check now resolves the target against the root before
  rejecting.

## [0.10.0] - 2026-08-05

Self-contained cross-platform builds. A cosmo `hull` on a stock machine with no
pre-installed toolchain can now produce a working APE, capped by the self-hosted
Windows story: `hull tools install cosmocc` side-loads a trimmed, signed
compiler+shell bundle and `hull build` drives it transparently. Rounds out with
in-process `hull test` harness parity, the Makefile modularization, and a sweep
of stdlib audit follow-ups.

### Added

- **Self-contained `hull build` on stock Windows.** A cosmo `hull` plus `hull
  tools install cosmocc` (a trimmed cosmocc + busybox-w64 bundle, published as
  `hull-cosmocc.tar` and Ed25519-signed in the release) builds a working APE on
  a stock Windows box with no pre-installed toolchain. The `cosmocc` tool is
  registered in the side-load registry on the same trust chain as `hull update`
  (fetch the release-signed `hull.sha256`, verify the asset's SHA-256, atomic
  install to `$HOME/.hull/tools/`).

### Changed

- **In-process `hull test` harness parity.** The test harness now wires the fs
  capability from the manifest, so `blob.*` / `fs.*` / `fs.mmap` work under `hull
  test` exactly as they do under `hull dev`; and it supports streaming multipart
  bodies (`req:multipart()` / `req.multipart()`) by pre-feeding the whole
  synthetic body. Both runtimes.
- **Build modularization.** The monolithic Makefile is split into `mk/`
  fragments (features / vendor / platform / …), ~40% smaller, gated by
  resolved-value parity so the split is behavior-preserving.

### Fixed

- **Windows:** `blob.init` / `hl_mkdir_p` failed on Windows because a `mkdir` of
  a drive-root component (`/C`, `/D`) returns `EIO` (not `EEXIST`) under
  Cosmopolitan; `hl_ensure_dir` now stat-checks for an existing directory on any
  `mkdir` errno. (Was mis-filed as "spaces in the project path break the blob
  sandbox.")
- **Stdlib audit follow-ups:** `csrf.js` per-pair body cap (parity with Lua); a
  `build.lua` musl SQLite-engine-probe fix; auth-flows nil-guards (both
  runtimes); `i18n.js` own-property interpolation guard; `template.lua`
  `__`-prefix identifier rejection.

## [0.9.0] - 2026-08-01

The fully-composable base. Every remaining reducible subsystem - the WASM
interpreter, the SQLite engine, the image codecs, mbedTLS, and the Keel event
loop itself - becomes an auto-composed feature, and the distributed `hull`
embeds the SLIM base that drops all of them. `hull build` composes back only
what the app declares, statically at build time (no `dlopen`, no runtime
plugins). A stock build of an `app.main` compute or CLI tool links zero Keel,
mbedTLS, SQLite, and WASM (~2.1 MB, versus ~6.5 MB for a full web app). Flavors
collapse into build.lua presets on that base. This completes the composable-base
arc begun in 0.8.0.

### Added

- **WASM as an auto-composed feature (#118).** The native base is compute-less;
  `hull build` composes the WAMR core + the per-runtime `compute` binding back
  on a two-signal gate (a declared `hull/compute` cap, or a shipped
  `compute/*.wasm` that catches a WASM-backed `db.udf`). A compute-free app
  drops ~256 KB of WAMR. See `docs/wasm_feature.md`.
- **Image codecs as an auto-composed feature (#138).** The base is image-less;
  it composes `libhull_feature-image.a` + the per-runtime `image` binding only
  when the app declares `hull/image` (the `needs_image` gate), so a compute app
  drops ~146 KB of vendored stb. The subtractive `HL_ENABLE_IMAGE=0` knob still
  drops it entirely. See `docs/image_feature.md`.
- **SQLite as an auto-composed feature (#123-#132).** The base ships the DB core
  (the `HlDbBackend` vtable + registry) but not the SQLite engine; it composes
  `libhull_feature-sqlite.a` + the per-runtime udf bridge only when the app uses
  `db` (the `needs_sqlite` gate). A db-free app links zero SQLite. See
  `docs/sqlite_feature.md`.
- **mbedTLS / TLS as an auto-composed feature (#139-#147).** The crypto HMAC and
  asym-verify backends move behind weak hooks and the TLS transport behind a
  seam; the base is TLS-less and composes `libhull_feature-tls.a` only when the
  app needs TLS - an HTTP module, or a `--with=postgres`/`mysql` net-DB
  connection (the `needs_tls` gate, #158). A plaintext app links zero mbedTLS;
  `crypto.*` stays fully available via the portable backend. See
  `docs/tls_feature.md`.
- **The Keel event loop as an auto-composed feature (#148-#153).** The base is
  Keel-free: an `app.main` runner (`serve_cli.c`) on a Keel-less async backend
  (`async/poll.c`). `hull build` composes `libhull_feature-keel.a` (the KlServer
  loop + `libkeel.a`) only when the app needs HTTP (the `needs_http` gate). A
  compute app runs `app.main` / `compute.async` and links zero Keel. See
  `docs/keel_feature.md`.

### Changed

- **The distributed `hull` now embeds the SLIM app-build base** (SQLite-less +
  TLS-less + Keel-less), so a stock `hull build` composes every subsystem up
  from the minimum. Nothing to install or flag: the runtime, HTTP, WASM, image,
  SQLite, TLS, and Keel archives are embedded in `hull` and auto-composed per
  app. Cosmo is exempt (a fat APE cannot force-load native feature archives), so
  its base keeps everything compiled in.
- **`--flavor=pure-compute` is now a build.lua preset (#154), not a pre-built
  platform library.** Since the base already composes, the preset only
  *validates* that the app declares no HTTP/TLS. The pre-built per-flavor
  platform libs and their release matrix were removed. `hull flavor install
  pure-compute` reports "preset flavor, nothing to install"; `hull flavor list`
  shows it as `preset (default base)`.
- **Composed-feature signing extended.** `package.sig.gethull.composed`'s
  `platform_domain` now attests the TLS, Keel, WASM, image, and SQLite archives
  in addition to the runtime + HTTP + tui archives; runtime `--verify-sig` (§5c)
  refuses to boot on any tamper. `HL_PLATFORM_PUBKEY_HEX` is a real key, so §5c
  enforces on every released binary. See `docs/composed_feature_signing.md`.

### Fixed

- **serve:** resolve the default DB path at runtime, not compile time (#155), so
  an HTTP app on the SQLite-less SLIM base initializes cleanly.
- **build/flavor:** default the Keel compose probe to skip (fail-safe) and make
  the flavor asset NULL-safe (#157, audit follow-up).
- **release:** drop the deleted per-flavor SBOM globs left over from the
  flavor-to-preset move (#156).
- Rolled-in pre-arc fixes: udf ctx double-free on `sqlite3_create_function_v2`
  failure (#134), tool-plugin / stdlib / cap audit hardening (#135), agent
  manifest extraction for DB-requiring apps (#136, #137).

## [0.8.0] - 2026-07-27

The composable runtime + HTTP base. The two largest always-present layers - the
script interpreters and the HTTP stack - move out of the app-build base and
compose back only when the app needs them.

### Added

- **Runtimes as composable features (#113).** The base is runtime-less; `hull
  build` composes exactly one interpreter (Lua or JS), auto-inferred from the
  entry extension (`app.lua` -> lua, `app.js` -> js) and embedded in `hull`. A
  single-runtime app no longer carries the other VM.
- **HTTP as a composable feature (#114, Phases A-D).** The HTTP core caps and the
  per-runtime web bindings (routes, `res:*`, ws/sse/smtp, the in-process test
  harness) split behind a weak seam into `libhull_feature-http.a` +
  `libhull_feature-http-<rt>.a`, composed only when the manifest declares an HTTP
  module (the `needs_http` gate). A genuine `app.main` CLI / compute app links
  only the pure runtime. The `server-only` / `client-only` flavors were removed
  (the HTTP axis is `full` vs `pure-compute`).
- **Composed-feature signing (#114).** `hull build` records every composed
  archive into `package.sig.gethull.composed`, split into a platform-key-attested
  `platform_domain` and a release-key-attested `release_domain`; runtime
  `--verify-sig` (§5c) verifies the platform domain against the embedded platform
  key. See `docs/composed_feature_signing.md`.

## [0.7.0] - 2026-07-24

The composable-features release. Optional heavy subsystems (analytics,
extra SQL backends, GPU, terminal UI) move OUT of the base binary and
become **composable features** added at build time with `hull build
--with=<name>` and installed by end users with `hull feature install
<name>`. The base stays lean; you pay only for what you compose in.

### Added

- **Composable features (`hull build --with=<name>`).** A large optional
  subsystem now ships as its own signed static archive
  `libhull_feature-<name>-<arch>.a` and is composed into an app binary at
  build time, orthogonal to the subtractive `--flavor` axis. Selection is
  inferred from the app manifest (a `duckdb://` connection, a `hull/tui`
  module) or forced with `--with=`. Five features ship, all native-only:
  `duckdb`, `postgres`, `mysql`, `gpu`, `tui`. End-user tooling: `hull
  feature install <name>` / `feature list` / `feature uninstall <name>`,
  the same Ed25519-signed `hull.sha256` trust chain as `hull update` /
  `hull flavor install` (no new keys). A cache-sourced feature lib is
  re-verified against its signed manifest before linking (closes the
  install-to-build TOCTOU). See `docs/features_and_flavors.md`.
- **PostgreSQL backend** (feature `postgres`). Pure-C PostgreSQL wire
  client, no libpq: SCRAM-SHA-256 auth, `sslmode=disable..verify-full`
  TLS over the shared TLS client, typed decode by OID, `?`-to-`$n`
  placeholder rewrite with params always bound, dialect-portable
  migrations. Reached by a `postgres://` / `postgresql://` DSN on
  `hull/db`. Real-Postgres-16 E2E in CI (auth + TLS + migrations +
  `db.async` + stdlib).
- **MySQL / MariaDB backend** (feature `mysql`). Pure-C MySQL/MariaDB wire
  client, no libmysql/libmariadb: `mysql_native_password` +
  `caching_sha2_password` auth, TLS, text `COM_QUERY` for param-less and
  binary prepared statements for parameterized queries (no value ever
  touches SQL text), backtick dialect, `INSERT ... ON DUPLICATE KEY
  UPDATE` upsert. One backend serves both `mysql://` and `mariadb://`.
  Real-MySQL-8 E2E in CI.
- **DuckDB OLAP backend** (feature `duckdb`). Embedded columnar analytics
  engine, reached by a `duckdb://` DSN. Composed with `hull build
  --with=duckdb` (needs `--compiler=system`; a C++ engine can't link
  under the embedded TinyCC).
- **GPU compute** (feature `gpu`). The base ships the generic GPU dispatch
  layer; the `gpu` feature fills the concrete wgpu-native backend, reached
  by `gpu.*`. `hull build --with=gpu`.
- **Terminal UI** (feature `tui`). The `hull.tui` subsystem moved out of
  the native base (a TUI-free base links ~80-150 KB leaner); an app that
  declares `hull/tui` composes it back automatically (auto-inferred, so a
  plain `hull build` of a TUI app just works). The hull toolchain keeps
  its own `--tui` commands by force-loading the feature archive.
- **Optional module declarations (`"hull/gpu@1?"`).** A trailing `?` on a
  manifest module spec marks it optional: when the build lacks the
  capability and no matching feature is composed, the resolver skips it
  and the require/import returns a soft-absent value (`nil` / `null`)
  instead of failing app load, so an app can use a capability when present
  and fall back when not.
- **`crypto.constant_time_eq` / `crypto.constantTimeEq`** (Lua / JS): a
  constant-time byte-string equality primitive compared in C. `hull/jwt`
  (HS256) and `hull/web/middleware/csrf` now route their HMAC-signature
  compare through it instead of an in-interpreter loop, matching
  `hull/crypto/envelope` and removing interpreter-timing variance.
  Functionally identical (both were already non-early-exit); a
  defense-in-depth consistency change.

### Changed

- **TinyCC is no longer embedded in the binary; it is a side-loaded
  tool.** `hull tools install tcc` (or a `tcc` on `PATH`); resolved at
  build time via `hl_tools_lookup_path` (`~/.hull/tools` -> `dirname(hull)`
  -> `$PATH`). The binary is ~404 KB lighter; macOS now defaults
  `HL_ENABLE_TCC=0` (its ELF output was unusable there anyway). Same
  signed trust chain as every other side-loaded tool.
- **DSN-scheme backend routing.** `hl_db_backend_select` picks the backend
  per connection by DSN scheme; each backend declares the schemes it
  claims. A reserved-but-uncompiled scheme (`postgres://` / `mysql://` /
  `duckdb://` on a base binary) now fails with a specific `hull feature
  install <name>` hint instead of a generic error.
- **`HlDbDialect` descriptor.** Dialect facts (identifier quoting,
  placeholder style, upsert style, `RETURNING` support, autoincrement DDL)
  consolidated into one backend-owned struct in `.rodata`, exposed to
  app/stdlib code as `conn.dialect`. Groundwork for a future stdlib query
  builder; `quote_identifier` / `autoincrement_id_ddl` stay as
  descriptor-sourced back-compat aliases.

### Security

- **`network_outbound` sandbox grant for declared network databases.** The
  kernel-sandbox outbound-socket grant was gated ONLY on the `http.fetch`
  `hosts` allowlist, ignoring the databases config, so a sandboxed DB-only
  app (a `postgres://` / `mysql://` connection, no `http.fetch`) was
  pledge-SIGKILLed the moment it dialed its own database. Now also granted
  for a declared network DB connection (manifest `databases.named` /
  `databases.dynamic` net scheme or `$VAR` env-ref, or a `-d` net DSN).
  Outbound-only (no bind/inbound). Linux CI now exercises the grant under
  the real sandbox (the DB E2Es no longer use `--no-sandbox`).
- **Post-feature C / Lua / JS audit hardening.** Case-insensitive DSN
  scheme match in the sandbox (an uppercase-scheme named DSN was
  under-granted -> connect-time self-DoS); fail-closed re-verification of a
  cache-sourced feature lib (a missing verify binding must abort, not link
  unverified); plus the earlier A-H cross-surface audit batch.
- **CSV formula-injection sanitizer.** Opt-in on `csv.encode`: prefixes a
  cell beginning with `= + - @` (and tab/CR) so a spreadsheet does not
  execute exported data as a formula.
- **Build-time re-verify of installed per-flavor platform libs (closes the
  install-to-build TOCTOU).** `hull flavor install` now caches the signed
  manifest (`hull.sha256` + `.sig`) in `~/.hull/platform/`, and `hull build
  --flavor` re-verifies any lib it pulls from that cache before linking, fully
  offline, via `hl_release_io_verify_local_asset` (`tool.platform_verify`): the
  manifest signature is re-checked against the EMBEDDED release pubkey (the
  trust anchor, not the writable cache dir), then the lib's SHA-256 is matched
  to the signed manifest. A tampered cached lib or a swapped/absent manifest
  fails the build with a reinstall hint; a lib the developer built locally
  (`make platform-<flavor>`) is trusted as-is. Verified end-to-end against the
  v0.6.0 release (valid lib links, tampered lib rejected).
### Fixed

- JS `csrf` middleware session-cookie fallback defaulted to `"hull.sid"`
  instead of the session/auth middleware's `"hull_session"`, so the fallback
  could never find the cookie. Aligned to `"hull_session"`.
- GPU: destroy the GPU context on shutdown in composed `--with=gpu` builds
  (leak on graceful exit); resolve `HlJS` via `JS_GetContextOpaque` rather
  than a phantom global (JS GPU binding); zero-init a pipeline stage before
  the non-table skip in the Lua path (uninitialized read).
- `health.js` ReferenceError + Lua/JS stdlib parity hardening (audit
  follow-ups).
- DB E2E flakes: poll for real app-server / TCP+SCRAM readiness in the
  Postgres and MySQL suites instead of a fixed sleep.

### Docs

- The **feature / flavor / tool / stdlib** extension taxonomy and its
  classification decision-procedure (`CLAUDE.md`, `docs/roadmap.md`); a full
  **Redis / Valkey** connection-feature spec (`docs/roadmap_next.md`, the
  first non-SQL connection seam); composable-features + optional-module
  documentation; the ORM-vs-query-builder scope note (`hull/query` compiler
  in scope, generic ORM out).

## [0.6.0] - 2026-07-10

### Build flavors

- **Signed published cosmo per-flavor platform libs + cosmo `hull platform
  install`.** The release pipeline now builds each cosmo flavor lib
  (server-only / client-only / pure-compute) on its **own fresh runner** and
  publishes the dual-arch pair
  `libhull_platform-<flavor>.{x86_64,aarch64}-cosmo.a`, covered by the
  Ed25519-signed `hull.sha256`. `hull platform install <flavor>` on a cosmo
  hull fetches + verifies the pair into `~/.hull/platform/`, and `hull build
  --flavor` finds it there (previously cosmo flavor libs were build-from-source
  only). Isolated producer: a second cosmo platform build in one CI job
  corrupts the dynamic loader (system cc/sh can't mmap libc; not a resource
  limit), so each flavor builds alone. `platform.c` was already cosmo-ready;
  `build.lua`'s cosmo `--flavor` branch gained the `~/.hull/platform` lookup.

## [0.5.0] - 2026-07-10

### Build flavors

- **All four HTTP build flavors now link clean and are CI-covered.**
  Fixed the `HL_ENABLE_HTTP_CLIENT=0` (server-only) and `HL_ENABLE_HTTP=0`
  (pure-compute) link breaks and added both to the `flavors` matrix in
  `.github/workflows/ci.yml` (each builds, runs `hull version`, and runs
  an `app.main` exit-code smoke). Server-only: `release_io.c`'s offline
  helpers (used unconditionally by `hull verify-self`) are no longer gated
  out alongside the HTTPS fetch path. Pure-compute: with both HTTP halves
  off, mbedTLS is dropped entirely, so Hull's own hashing now runs on
  in-tree implementations (hand-rolled SHA-1, the cap layer's
  self-contained SHA-256, TweetNaCl SHA-512, and a portable HMAC backend)
  instead of `mbedtls_sha*` / `mbedtls_md_hmac`. Default and HTTP-on builds
  are byte-for-byte unchanged.
- Documented the pure-compute flavor in `CLAUDE.md` ("Pure-compute builds")
  with the mbedtls-free hashing path, the contributor invariant (core code
  must hash via the cap layer, never mbedTLS directly), and refreshed the
  flavor binary-size table to measured values.
- **`hull build --flavor=full|server-only|client-only|pure-compute`** builds
  a flavored app binary from a full hull, linking a locally-built
  `libhull_platform-<flavor>.a` (`make platform-<flavor>`) and validating the
  app's manifest against the TARGET flavor's caps (a module needing a dropped
  subsystem is rejected at build time). **`--flavor=auto`** infers the
  minimal flavor from the declared modules. Design: `docs/build_flavors.md`.
  Along the way: fixed the no-keel platform archive (missing `sh_seal_arena`),
  a `tool.modules_resolve` parser that ignored the canonical array module
  form, and `serve_cli.c` not detecting a built binary's embedded app.
- **`hull platform install <flavor>` + signed published per-flavor platform
  libs.** Releases now publish `libhull_platform-<flavor>-<arch>.a` for the
  three native arches, covered by the Ed25519-signed `hull.sha256`. `hull
  platform install` fetches + verifies them into `~/.hull/platform/`, and
  `hull build --flavor` uses the cached lib, so end users no longer have to
  build the platform lib from source. Same trust chain as `hull tools
  install`, factored into one shared `hl_release_io_fetch_verified_manifest`.
  Cosmo flavor libs stay build-from-source for now (`make
  platform-cosmo-<flavor>`).

## [0.4.0] - 2026-06-17

HTMX widget tier completed (8 widgets total: toast, confirm, form,
search, inline-edit, sort, pagination, table) and shipped with
browser-driven Playwright E2E coverage. Three production-affecting
bug fixes in the `hull build` + sandbox pipeline: any app declaring
`manifest.fs.write` was silently broken when shipped via standalone
binary, and `static/vendor/*` assets weren't getting embedded.
Confirm widget fixed twice (open only on `hx-confirm`; resume via
`htmx.ajax` to work around htmx 2.0.9's deferred-`issueRequest`
no-op). 31 commits since v0.3.0.

### Added - HTMX widget tier (§1.5.g)

- **`hull/web/htmx/toast@1`** (Lua + JS). Server-fired toasts via
  `HX-Trigger` header - `toast.success(res, msg)` /
  `toast.info(res, msg)` / `toast.warning` / `toast.error` /
  `toast.show(res, msg, opts)`. Auto-dismiss with configurable
  duration, deduplication by id (server-controllable), single-
  instance container appended lazily on first toast. ~150 LOC of
  structural CSS + client JS.
- **`hull/web/htmx/confirm@1`** (Lua + JS). `confirm.attrs(question,
  opts?)` produces `hx-confirm` + `data-confirm-*` attribute string
  for splicing into delete buttons. Replaces the browser's
  `window.confirm()` with a styled native `<dialog>`. ~140 LOC.
  Single-instance dialog (second prompt overwrites first), Escape
  + backdrop click both map to cancel.
- **`hull/web/htmx/form@1`** (Lua + JS). Validation-error rendering
  + auto loading state. `form.errors(validation_result) -> errs`,
  `form.field_error(errs, "name") -> "<small class=...>" or ""`,
  `form.field_attrs(errs, "name") -> "aria-invalid=true ..." or ""`.
  Client JS toggles `aria-busy="true"` + `disabled` on submit
  buttons during in-flight htmx requests; restores on
  `htmx:afterRequest`. ~75 LOC.
- **`hull/web/htmx/search@1`** (Lua + JS). `search.input_attrs(opts)`
  produces a debounced `<input>` attribute string
  (`hx-get` + `hx-trigger="input changed delay:Nms"` +
  `hx-target` + optional `hx-push-url`).
  `search.results_attrs(opts)` for the result container.
- **`hull/web/htmx/inline-edit@1`** (Lua + JS). Click-to-edit single
  fields: `inline_edit.cell(opts) -> read view`,
  `inline_edit.editor(opts) -> edit form`. Two routes + one PATCH
  pattern; ~30 LOC of server helpers.
- **`hull/web/htmx/sort@1`** (Lua + JS). Sortable column headers
  driven by `?sort=col[:asc|desc]`. `sort.parse(req, opts)` reads
  + allowlist-validates the query param;
  `sort.header_attrs(col, current, opts)` returns the htmx attrs
  for a `<th>`. Configurable `opts.swap` for the swap target.
  Client JS (sort.js) adds Enter / Space keyboard activation
  without relying on htmx trigger filters (which need
  `unsafe-eval` and conflict with the `csp = "htmx"` preset).
  Native `<th>` semantics + `tabindex="0"` + `aria-sort` - no
  `role="button"` override (would invalidate `aria-sort`).
  ~30 LOC.
- **`hull/web/htmx/pagination@1`** (Lua + JS). `pagination.nav(total,
  opts)` wraps existing `hull/web/pagination@1` page-math and
  emits htmx-attributed nav HTML. Replaces hand-written nav
  partials.
- **`hull/web/htmx/table@1`** (Lua + JS). `table.render(rows,
  schema, opts)` composes sort + inline-edit per column via a
  schema array. Custom `render(value, row)` callback for cells.
  ~155 LOC; the grid pattern of every admin / data UI in one
  helper.
- **CSP preset `csp = "htmx"`.** Manifest sugar - expands at
  startup to a known-good policy for SSR htmx apps with stdlib
  JS from `/static/`: `default-src 'none'; script-src 'self';
  style-src 'self' 'unsafe-inline'; img-src 'self' data:;
  connect-src 'self'; form-action 'self'; frame-ancestors 'none'`.
  Cheaper than the nonce-based `hull/web/middleware/csp@1` for
  apps that don't need per-request nonces.
- **Stdlib static + template VFS.** `stdlib/static/hull/<module>/*`
  files are embedded in the platform library and served at
  `/static/hull/<module>/*`. Widget CSS and client JS ship through
  this path so apps just add one `<link>` and one `<script>` per
  widget - no vendoring, no per-app bundling.
- **`htmx.trigger(res, name, payload, opts?)`** with `opts.timing`
  to pick `HX-Trigger` / `HX-Trigger-After-Settle` /
  `HX-Trigger-After-Swap`. Replaces the older
  `trigger_after_settle` / `trigger_after_swap` variants.
- **`docs/htmx_widgets.md`** - long-form usage guide for the eight
  widgets, the handler-pre-render pattern (templates can't call
  functions; widget helpers run once in the handler and the
  resulting strings flow into template data), setup checklist
  with htmx-config requirements.
- **`examples/htmx_widgets_register`** - exercises every widget in
  one CRUD page (asset register). Doubles as the UX-test surface
  and the playwright suite's primary target.

### Added - Browser E2E suite (Playwright + axe-core)

- **`tests/e2e_htmx_playwright.sh`** + **`tests/e2e_htmx_playwright.mjs`**.
  Headless Chromium driven by Playwright; tests
  `examples/htmx_widgets_register` (all 8 widgets) and
  `examples/hypermedia_photos` (both Lua AND JS runtimes -
  runtime-parity gaps surface as concrete FAIL lines). Catches
  things curl can't: CSS actually applies, htmx swaps fire,
  widget JS executes under the `csp = "htmx"` strict preset,
  sort widget Enter / Space keyboard activation works, CRUD
  round-trip with CSRF + session, confirm-yes-deletes-row.
- **Two modes.** `make e2e-htmx-playwright` (dev) launches
  `hull <app.lua>` so files come off disk;
  `make e2e-htmx-playwright-build` (build) runs `hull build`
  first and launches the standalone binary, exercising the
  embedded-VFS code path. 33 assertions in either mode
  (widgets 15 + photos[lua] 9 + photos[js] 9). Caught
  the `static/vendor/*` and `fs.write` resolution bugs.
- **`@axe-core/playwright` WCAG scan** on initial page load,
  per suite. FAILs on `critical` / `serious` violations; logs
  `moderate` / `minor` as informational. Caught three real
  bugs (sort widget `aria-allowed-attr`, two `color-contrast`
  cases, one `heading-order`) - all fixed in stdlib + the
  example app.
- **Failure artifacts.** Each suite writes a Playwright
  `trace.zip` (per-action DOM snapshots, network log, console,
  screenshots) and a `final.png` to `build/playwright-artifacts/`
  on failure only (no spurious uploads on success). CI uploads
  via `actions/upload-artifact@v4` gated on `if: failure()`.
  Local runs print the `npx playwright show-trace` invocation.
- **CI matrix.** New `htmx-browser` job runs both dev and build
  modes on Linux + macOS. Playwright + Chromium install cached
  via `actions/cache@v4`; skips cleanly when node / npm absent.

### Added - Build / runtime infrastructure

- **`hl_tool_find_files_ex(..., include_vendor)`** in the C tool
  cap. `hl_tool_find_files` kept as a back-compat wrapper. Lua
  binding accepts `opts.include_vendor = true` (default false)
  so static-asset walks no longer silently drop `static/vendor/*`.
- **`sandbox_resolve_manifest_path(app_dir, relpath, ...)`** -
  shared cross-platform helper that joins app_dir + relpath,
  pre-mkdirs, then `realpath()`s. Used by both seatbelt SBPL
  build (macOS) and the unveil setup (Linux / OpenBSD / Cosmo)
  so the sandbox allows the SAME absolute directory the
  capability layer (`hl_cap_blob_init`, `hl_cap_fs_validate`)
  resolves to.
- **`hl_serve_resolve_entry` canonicalizes `app_dir` to an
  absolute path** when the entry point has no slash (the standard
  case for `hull build` standalone binaries). Downstream
  `HlFsConfig.base_dir` is now always absolute, which
  `hl_blob_store_open` requires.

### Fixed

- **`hull build` silently dropped `static/vendor/*` assets.**
  `hl_tool_find_files`'s recursive walker hardcoded a skip on
  any directory named `vendor` - correct for source-file walks
  but wrong for `static/`, where apps put vendored CSS/JS
  (pico, htmx, etc.). Standalone binaries returned 404 for
  every `/static/vendor/*` request; pages rendered unstyled.
  `hull dev` was unaffected (reads from disk, bypasses the
  recursive walk). Caught by the new MODE=build playwright pass.
- **Standalone binaries with `manifest.fs.write` failed
  `blob.init`** (and any other capability that resolves paths
  via `HlFsConfig.base_dir`). The sandbox processed
  `policy->fs_write[i]` (e.g. `"data/"`) as cwd-relative for
  unveil / realpath / seatbelt, but `hl_cap_blob_init` resolved
  the same name against `app_dir`. When `cwd != app_dir` (always
  true in CI / production), the two interpretations disagreed
  and the app's writes were blocked at syscall time, with a
  confusing "blob.init: failed (check fs.write declares
  'data/blobs')" error that pointed at the wrong layer. Affects
  every app that declares `manifest.fs.write` - including
  `examples/hypermedia_photos` - when shipped via `hull build`.
  Fixed by resolving manifest paths against `app_dir` in the
  sandbox setup (both macOS seatbelt and Linux unveil paths).
- **Confirm widget popped its dialog on every htmx request.**
  `handleConfirm` did not check whether the triggering element
  actually had `hx-confirm`, so any htmx swap (search keystroke,
  form submit, sort header click) triggered the delete-confirm
  dialog. Early-return when `evt.detail.question` is empty
  (htmx sets it only when `hx-confirm` is present). Caught by
  the playwright suite while typing into the search input.
- **Confirm widget couldn't resume hx-delete requests.** In
  htmx 2.0.9, `evt.detail.issueRequest()` is a silent no-op
  for verbs like `hx-delete` on a standalone `<button>` - both
  sync inside the event AND deferred after the dialog closes.
  Verified by capturing the event externally and calling
  `issueRequest()` at various points: no path makes it fire.
  Workaround: `close()` now uses `htmx.ajax(verb, path, {source,
  target})` with the same config the original click would have
  produced, temporarily stripping `hx-confirm` from the source
  element so the resumed request doesn't re-trigger the dialog.
- **Sort widget broke keyboard accessibility under
  `csp = "htmx"`.** Used `hx-trigger="click, keyup[key=='Enter']
  from:this, keyup[key==' '] from:this"`. The `[expr]` filter
  syntax goes through `new Function()` eval, which the strict
  preset rejects (`allowEval:false`). htmx then dropped the
  entire trigger string - so Enter / Space AND the bare `click`
  both stopped working. Moved keyboard activation to a new
  `sort.js` client file that listens for keydown Enter / Space
  on `.hull-sort-header` and dispatches a real click. The
  `hx-trigger` collapses to just `click`.
- **Sort widget hard-coded `hx-swap="outerHTML"`.** When
  `opts.target` was a wrapping container (e.g. `#grid` holding
  table + nav + actions), outerHTML replaced the container
  itself with the response, destroying the target for any
  subsequent request that named `#grid`. Made `hx-swap`
  configurable via `opts.swap`; omitted by default so htmx
  uses its own default (`innerHTML`), which is correct for
  the common container-wrapping pattern.
- **Sort widget invalidated `aria-sort`.** Put `role="button"`
  on `<th>`, which overrode the implicit `columnheader` role.
  `aria-sort` is only valid on `columnheader` / `rowheader` /
  `gridcell`, so axe-core flagged it as `aria-allowed-attr`
  critical. Worse, screen readers said "Name, button" instead
  of "Name, column header, sorted ascending". Dropped
  `role="button"`; `tabindex="0"` + `sort.js` keyboard handler
  preserves activation.
- **`examples/hypermedia_photos/app.js` was never migrated to
  the §1.5.g widget tier.** Lua sibling had been; JS rendered
  `<input id="search-input">` with no `hx-*` attrs and delete
  buttons without `hx-confirm`. Mirrored the Lua wiring
  line-for-line: imports, manifest entries, pre-rendered
  attribute constants, plumbing through `rowData()` /
  `feedData()` / form re-render path.
- **A11y polish in `examples/htmx_widgets_register`** (all
  axe-surfaced): explicit text color on table headers so contrast
  stays WCAG-AA in both light and dark Pico; `.badge-retired`
  bumped from grey-500/grey-100 (~3.4:1, fail) to grey-700/grey-200
  (~7.5:1, AAA); `_form.html` `<h3>` → `<h2>` so heading order
  doesn't skip levels.

### Changed

- **`htmx.trigger(res, name, payload, opts?)`** with
  `opts.timing` is the canonical surface for firing client
  events. The earlier
  `trigger_after_settle` / `trigger_after_swap` /
  `triggerAfterSettle` / `triggerAfterSwap` variants are
  removed. Migration is mechanical:
  `htmx.trigger_after_settle(res, "foo", {x=1})` →
  `htmx.trigger(res, "foo", {x=1}, {timing="after-settle"})`.

## [0.3.0] - 2026-06-15

Production-grade authentication & authorization stack, streaming multipart upload, content-addressed blob storage with runtime caches, and asymmetric crypto. The auth stack alone went through **13 iterative security-review rounds** (rounds 1–13); the final round returned zero findings across three independent reviewers, marking convergence. Eight new stdlib modules ship in this release: `hull/web/auth-flows@1`, `hull/web/middleware/totp@1`, `hull/web/middleware/oauth@1`, `hull/web/middleware/audit-log@1`, `hull/web/auth-health@1`, `hull/web/pwned@1`, `hull/qrcode@1`, `hull/attachment@1`, `hull/blob@1`, `hull/mime@1`. (132 commits since v0.2.0.)

### Added - Authentication & authorization stack

- **`hull/web/auth-flows@1`** (Lua + JS). End-to-end auth flows on top of HMAC-signed envelopes: registration, email verification, login, password reset, magic link, email change (with revoke from old address), optional TOTP 2FA. Owns `_hull_auth_used_tokens` (single-use replay protection), `_hull_auth_pending_email_changes`, `_hull_auth_login_attempts` (per-user lockout). Pluggable user-storage callbacks; turnkey `standard_users` adapter for the common schema. Per-recipient email-storm rate limit, `public_origin` / `trusted_hosts` URL-origin gate (host-header injection class closed), strict user-sanitize allowlist with optional `user_sanitize(user)` hook. Settled API after 13 audit rounds.
- **`hull/web/middleware/totp@1`** (Lua + JS). RFC 6238 TOTP. Enroll → confirm → verify lifecycle with dual-row staging (pending vs confirmed) so re-enrollment doesn't lock out users who lost the new recovery codes mid-flow. Recovery codes single-use, PBKDF2-hashed, normalized (case + non-alphanumerics) so "ABCD-EFGH" and "abcdefgh" match. Constant-time digest compare. At-rest secrets stored under a versioned NaCl-secretbox scheme with multi-key rotation (`encryption_keys = {[1]=OLD, [2]=NEW}`); lazy-rekey on verify, batch `totp.rekey()` for active migration. Per-user brute-force lockout (`max_failed_attempts=5`, `lockout_duration=15min`); per-IP lockout opt-in via `trust_xff` flag. Auto-daily prune of orphaned pending rows via `app.daily`.
- **`hull/web/middleware/oauth@1`** (Lua + JS). OIDC Authorization Code + PKCE. Verifies ID-token signatures against the IdP's JWKS (RS256/384/512, PS256, ES256/384). Presets for Google and Microsoft Entra; Microsoft `tenant=common` now passes via `issuer_pattern` (regex match) since the actual ID-token issuer is `/{tenant-guid}/v2.0`, not `/common/`. HMAC-signed state cookie binds (provider, state, nonce, PKCE verifier, return_to). Owns `/auth/:provider/login`, `/auth/:provider/callback`, `/auth/logout`. `on_login(req, res, provider, claims, tokens) -> path?` and `on_logout(req, res) -> path?` callbacks.
- **`hull/web/middleware/audit-log@1`** (Lua + JS). Append-only sign-in / auth-event log with per-device fingerprint (HMAC-salted hash of UA + IP-prefix, deployment-private salt). Records `login_success`, `login_failure`, `password_reset_completed`, `email_changed`, `email_change_revoked`, custom kinds. `audit_log.list(user_id, opts)` and `list_devices(user_id)` for /devices UI. `is_new_device(user_id, req)` for new-device notifications. Auto-daily cleanup (`opts.retain_days = 365`); manual `audit_log.cleanup()`. Migration helper `recompute_fingerprints()` for salt rotation (paged + bounded by `max(id)` snapshot, in-process mutex with 1h staleness, breaks only on empty page). `cleanup_status() -> "scheduled" | "external" | "missing"` tri-state probe.
- **`hull/web/auth-health@1`** (Lua + JS). Runtime health probes for the auth stack: session table presence + count, audit-log cleanup status, pwned reachability (`not_yet_checked` / `reachable` / `fail_open` tri-state), TOTP enrollment count, RBAC tables. `auth_health.check({include_counts = false})` for the JSON output (counts gated since enumeration is recon material). `auth_health.routes(app, {auth_check})` mounts `/admin/auth-status` behind a required gate (admit on literal `true` only; thenable returns 500; throw returns 401; falsy returns 403). Backs the `hull agent auth-status` CLI.
- **`hull/web/pwned@1`** (Lua + JS). HIBP k-anonymity check (`api.pwnedpasswords.com/range/<first-5-hex-of-SHA1>`). 80KB embedded SecLists-10K blocklist for offline / air-gapped operation (binary-searched). Single-flight request cache, fail-open on network error with a one-shot warn. `pwned.health()` surfaces `{ok, status, last_check_at, last_error}` for the auth-health probe. Apps must add `api.pwnedpasswords.com` to `manifest.hosts`.
- **`hull/qrcode@1`** (Lua + JS). Pure-Lua / pure-JS QR Code generator (ISO/IEC 18004). SVG output with EC level + scale options. Used by `totp.enroll()` to render the authenticator-app QR. Color allowlist on `opts.dark` / `opts.light` so user-input wiring doesn't break out into arbitrary SVG.

### Added - Multipart upload, attachments, blob storage

- **Streaming multipart iterator (`req:multipart()` Lua / `req.multipart()` JS).** Routes opt in via `app.<verb>(..., { multipart = {...} })`. Iterator-shaped: each part yields `{name, filename, content_type}` plus `part:chunks(n)` / `part.chunks(n)` for byte-streaming reads and `part:read()` / `part.read()` for whole-part buffering. Binary-safe - Lua returns byte strings, JS returns `ArrayBuffer`. Caps (`max_part_size`, `max_total_size`, `max_parts`, `max_headers_size`, `max_input_buffer`) surface as parser errors the handler can `pcall` / try-catch to write structured 4xx responses. 94/94 e2e cases in `tests/e2e_multipart.sh` across both runtimes. See [docs/multipart.md](docs/multipart.md). Roadmap §1.5.b-2.
- **Incremental SHA-256 hasher.** `crypto.create_sha256()` / `crypto.createSha256()` returns an object with chainable `:update(bytes)` / `.update(bytes)` and a one-shot `:digest()` / `.digest()` (lowercase hex). Update-after-digest and double-digest both raise. Designed for streaming multipart digests but works for any incremental hashing use.
- **`hull/attachment@1`** (Lua + JS). Store, retrieve, delete file attachments backed by `hull/blob@1`. `attachment.store(part)` ingests a multipart `Part` via `blob.writer()` (content-addressed, dedupes identical bytes). `attachment.metadata(id)`, `attachment.read(id)`, `attachment.read_to_file(id, path)`, `attachment.delete(id)`. Companion `hull/web/attachment-serve@1` for serving with Content-Type + ETag + Range. Reference apps: `examples/hypermedia_photos` (photo gallery), `examples/hypermedia_todo` (photo uploads). Roadmap §1.5.b-4.
- **`hull/blob@1`** (Lua + JS). Content-addressed blob storage. `blob.writer()` returns a streaming writer (`:write(bytes)` / `.write(bytes)` + `:finalize()` / `.finalize()`) that returns the content-hash id. `blob.reader(id)` for streaming reads. Used as the low-level CAS layer for attachments, runtime bytecode caches, template caches, AOT compute caches, and `hull tools install`. Per-blob hard-link layout so duplicate writes are free. See `docs/blob.md`. Roadmap §1.5.b-3.5.
- **`hull/mime@1`** (Lua + JS). MIME type sniffer (magic-bytes + extension fallback). Used by attachment-serve. Roadmap §1.5.b-3.

### Added - Crypto cap + asymmetric verification

- **Asymmetric signature verification in the crypto cap.** RS256 / RS384 / RS512 / PS256 / ES256 / ES384 via mbedTLS. `cap/crypto_asym_mbedtls.c` backend behind a vtable; surfaces in stdlib as `crypto.verify_asym(alg, pem, message, sig)`. JWT module (`hull/jwt@1`) now dispatches on alg: HS256 (HMAC) AND RS/ES (asymmetric). Allowlist enforced BEFORE key resolution to defeat alg-confusion (e.g. token claims RS256 against an HS256-only allowlist → rejected before the key is ever hashed). Used by OAuth's OIDC ID-token verification.
- **`crypto.x509_pubkey_pem(cert_der_or_pem)` helper.** Extracts the SPKI public key in PEM from an x509 cert. Used to convert IdP JWKS `x5c` entries to PEM for the asymmetric verifier.
- **HMAC-SHA256 routed through a backend vtable** (`HlHmacBackend`). Same shape as the asymmetric and database vtables; mbedTLS is the default. Closes the round-1 audit finding that crypto primitives should follow Hull's vtable convention.
- **HMAC-SHA1 added** (HOTP/TOTP prerequisite).
- **`crypto.hex_encode` / `crypto.hex_decode` in the cap layer.** Lifted from per-module ad-hoc implementations; now a single binary-safe helper. (Stdlib modules that need byte-safe hex for non-ASCII bytes still use a local `bytesToHex` / `bytes_to_hex_local` because `crypto.hex_encode` for `string` input goes through QuickJS's UTF-8-inflating C boundary; documented in the relevant modules.)
- **`crypto.sha256` SHA-NI runtime dispatch** on Linux/Cosmo for arm64 + x86_64 (`cap/crypto_sha256_*`). Falls back to mbedTLS when the CPU doesn't support the extensions.

### Added - Runtime caches + CAS infrastructure

- **`hull/blob@1` low-level CAS** (`hl_blob_store_*`) powering everything content-addressed in Hull: attachment storage, Lua + JS bytecode caches, Lua + JS template caches, compute AOT cache (`wamrc` output memoization), `hull tools install`. Per-blob hard-link layout so duplicate writes are free; LRU/FIFO eviction via `hull cache prune`.
- **`hull cache` CLI surface.** `hull cache list` (per-kind entry count + size), `hull cache prune --max-size=N --max-age=N --kind=K [--dry-run]`, `hull cache clear --yes [--kind=K]`, `hull cache verify`. Plus `--json` output. Cache registry is a single source of truth shared between `hull doctor` and `hull inspect`.
- **`HULL_CACHE_DIR` env var** for per-app cache isolation in multi-tenant deployments. The `tools/` store stays in `$HOME/.hull/` regardless (signed durable downloads).
- **Persistent Lua + JS bytecode caches** at `~/.hull/blobs/runtime/{lua-bytecode,js-bytecode}/`. Reduce cold-start time on `hull dev` / re-init.
- **Persistent Lua + JS template caches** at `~/.hull/blobs/runtime/{lua-template,js-template}/`. Templates compile once, reuse across processes.
- **Compute AOT cache** keyed on the WASM bytes + `wamrc` invocation hash.
- **`hull tools install`** now routes through `blob_store` with a symlink-as-tool layout so a single binary backs multiple symlink names.
- **`stdlib/context/`** task-discoverable docs: `multipart.md`, `blob.md`, plus existing entries surface via `hull agent context --task=<name>`.

### Added - Streaming-handler routes (Keel v2.1+ pre-body dispatch)

- **`kl_server_route_streaming_async()` integration** lets Lua/JS handlers run BEFORE the body is fully buffered, enabling the multipart iterator and mid-stream early-exit on parser caps. Hull's body cap (`HL_ENABLE_HTTP_SERVER`'s 16 MiB default) is no longer the only knob - per-route multipart caps surface as structured 4xx without consuming server memory.

### Added - Build / agent / CI

- **`hull agent auth-status`** subcommand backs the auth-health probe over the CLI. Used by ops dashboards.
- **`hull agent attachment`**, **`hull agent blob`**, **`hull agent mime`** subcommands surface the new modules.
- **`hull modules available`** four-section grouping (Intrinsic / Core / Web / Web middleware) updated with the eight new modules.

### Changed (BREAKING)

- **`hull/web/auth-flows@1` API converged after 13 audit rounds.** Apps written against pre-v0.3.0 snapshots of any of `auth-flows` / `audit-log` / `oauth` / `totp` / `session` should re-read the module docstrings; option names and shapes were unified across runtimes during the audit cadence. Notable changes:
  - `auth_flows.init` now REQUIRES one of `public_origin` (single canonical URL), `trusted_hosts` (allowlist array of bare hostnames), or `trust_request_host = true` (explicit dev/test escape, init-time warn). Pre-v0.3.0 silently honored `req.headers.host` - host-header injection class. See round-9 HIGH-1.
  - `session.init({absolute_ttl = 86400})` is the new default (24 h hard cap on top of sliding TTL). Pass `false` to opt out; non-positive numeric values are coerced to nil with a warn.
  - `audit_log.init({fingerprint_salt = ...})` is REQUIRED (was silently `""` if missing). Run `audit_log.recompute_fingerprints()` ONCE during deploy if you had pre-v0.3.0 rows. Round-6 hardening.
  - `totp.verify(user_id, code, req)` now accepts an optional `req` for the per-IP gate. Apps wiring `totp_verify` callback in `auth-flows.init` should pass `req` through.
  - `strip_user_secrets` flipped from 1-field denylist (`password_hash`) to strict allowlist (`{id, user_id, email, email_verified}`) with optional `user_sanitize(user) -> safe_user` callback. Apps reading custom user fields in templates / `on_login` must wire the callback. Round-9 MEDIUM-6.
  - `is_email_ish` rejects bytes < 0x20 or == 0x7f.
- **Vendored Keel bumped through v2.0.0 → v2.1.0 → v2.1.1 → v2.1.2 → v2.2.0.** Streaming handler routes, mid-stream early-exit on parser errors, streaming-async pre-body dispatch, state-honoring fix on leftover-rc<0 / KL_PARSE_ERROR branches, synchronous-completion keep-alive force-off. Closes the previously-documented single-read `max_total_size` known limitation end-to-end.
- **DB SQL dialect helpers moved into the `HlDbBackend` vtable.** `db.table_columns()` and other dialect-aware queries dispatch via the backend rather than per-call SQL strings. SQLite is the only shipped backend today; PostgreSQL backend lands behind the same vtable.

### Fixed

- **Auth-stack: 13 rounds of iterative fixes.** Full per-round breakdown lives in the `git log --grep='^auth: round-'` history. Highlights:
  - Round 9 HIGH-1 - host-header injection in 5 click-through URL builders. Phishing-grade takeover via attacker-controlled `Host`. Pre-existing since auth-flows shipped.
  - Round 9 HIGH-2 - lockout counter never reset after window expiry; user got 1 attempt per 15min for 24h, not 5.
  - Round 9 HIGH-3 - `session.absolute_ttl = 0` killed every session on Lua (`0` is truthy in Lua, falsy in JS).
  - Round 10 HIGH-3 - Microsoft `tenant=common` preset rejected every login; strict `iss` equality failed against per-tenant issuer.
  - Round 10 HIGH-4 - `extract_ip` unconditionally honored X-Forwarded-For; trivially spoofable. `trust_xff` opt-in (default false).
  - Round 10 HIGH-5 - round-9 timing-collapse dummy PBKDF2 turned lockout into a CPU amplifier. Reverted.
  - Round 11 HIGH-1 - async `userSanitize` returning a Promise bypassed the round-10 allowlist (Promise is truthy object). Explicit thenable reject.
  - Plus ~50 MEDIUM / LOW items across rounds 5-12 covering parity gaps, operator-visibility, edge cases.
- **`hull manifest` and `hull inspect` on JS apps.** Previously the JS-runtime manifest-extractor was only reachable via the JS-bindings TU, so `hull inspect` (a build-tool command that doesn't link the JS runtime) failed on `app.js`. Extractor now lives in a runtime-neutral TU (`src/hull/manifest_extract_file.c`) reachable from both runtimes and from the build-tool commands.
- **`cap/crypto` swapped K constants in SHA-NI rounds 16-19.** SHA-256 produced wrong digests on Linux/x86_64 with SHA-NI enabled. Caught by the SBOM `binary_sha256` cross-check.
- **Multipart `multipart_config` zero-init on every route alloc** (Lua + JS). Stale config from a previous route could leak in if the struct wasn't zeroed. Caught by static analysis.
- **`blob_store` O_NOATIME on Linux for `track_access=0` reads.** Cache reads no longer perturb atime → no spurious LRU touches → eviction policy behaves as specified.
- **`hull/web/middleware/outbox` `cleanup({alsoFailed=true})` actually deletes failed rows** (JS only). Pre-fix `WHERE delivered_at <= ?` never matched failed rows (delivered_at IS NULL); now branched into `(state='delivered' AND delivered_at <= ?) OR (state='failed' AND created_at <= ?)`.
- **`hull/web/middleware/health` `/ready` actually emits the `stats` block** (Lua). Pre-fix `if server and http_server.stats then` - `server` was an undefined free global, branch was dead since the code was written.
- **`hull/qrcode` rejects malformed `opts.dark` / `opts.light`** so user-input wiring (e.g. `opts.dark = req.query.color`) can't break out into arbitrary SVG. Validates against a small color literal allowlist.
- **`hull/web/cookie` rejects `;` / CRLF / NUL in `opts.path`** to defeat Set-Cookie directive injection.
- **`hull/web/middleware/csrf` per-form-pair cap** (JS, parity with Lua). 256 pairs max.
- **`auth-flows.js`: avoid for-of destructuring** (`for (const [k, b] of map)`). Triggers a MSan use-of-uninit in QuickJS's `js_parse_destructuring_element`; surfaced repeatedly on CI MSan job. Workaround: `.forEach((b, k) => ...)`. Same pattern dropped in totp.js, qrcode.js.
- **MSan + UBSan CI job timeout** bumped from 10 → 15 min to fit the expanded auth-stack test surface.
- **14 scan-build / `-Wformat-truncation` findings** closed in one analysis pass.
- **2 cppcheck findings** closed; `HL_QJS_VERSION` propagated to cppcheck so QuickJS-version-dependent code stops being flagged.
- **JSON serialization moved to `sh_json` writer** in `cache`, `sbom`, `doctor`, `tools`, `version`, `serve` for streaming-safe output (no buffer-the-world).
- **Various e2e fixture fixes** for Linux Landlock (`data/` pre-creation), dash bashisms, and CI flakes exposed by first-time runs of new test suites.

### Security

- **13 iterative rounds of auth-stack security review** ran against `auth-flows` + `session` + `audit-log` + `totp` + `oauth` + `pwned` + `auth-health` between rounds 5 (initial) and 13 (convergence). Round 13 returned zero findings across three independent reviewers; the surface has converged. See `git log --grep='^auth: round-'` for the full per-round history.
- **Single-pass `/c-audit` + `/js-audit` + `/lua-audit` ran on the non-auth surface** after round 13. Two MEDIUM findings (outbox cleanup no-op; health.lua dead branch) shipped along with five LOW hardening items.
- **`/auth-audit` skill** (local, in `.claude/skills/`) encodes the iterative audit pattern: parallel-agent fan-out over three slices, git-log round-awareness, explicit "drop weak findings; zero is OK" instruction, report-only output. Not committed (`.claude/` is gitignored, matching `/c-audit` etc.); see the existing skill files for the convention.

## [0.2.0] - 2026-05-31

Hypermedia profile + web stdlib namespace reorganization. `hull init --profile htmx` now produces a complete HTMX + Pico app with CSP nonce, CSRF, session, flash, pagination, search, inline edit, loading indicator, form re-population, and idempotency wiring out of the box. Strictly-web stdlib modules moved under `hull/web/*` to parallel the existing `hull/middleware/*` precedent (full release notes: the GitHub release page or the GitHub release).

### Added

- **HTMX hypermedia profile.** `hull init --profile htmx` scaffolds a complete working app: HTMX 2.0.9 + Pico v2.1.1 classless (vendored, SHA-pinned), per-request CSP nonce, CSRF, session, flash messages, pagination, search-with-debounce, inline edit, loading indicator, form re-population, idempotency. 8/8 scaffold tests pass.
- **`hull/web/flash@1`** (Lua + JS). One-shot user notifications. Session-backed `flash.set` / `flash.consume` for POST/redirect/GET; `flash.trigger` for HTMX `HX-Trigger: {flash:...}` events. Hard dep on `hull/web/middleware/session@1`.
- **`hull/web/pagination@1`** (Lua + JS). Offset-based pagination. `pagination.from_query(req)` parses `?page=N&per_page=M`; `pagination.render(total, opts)` produces a windowed-links nav structure with ellipses for big page counts. Snake_case keys in both runtimes so the same template works for both.
- **`idempotency.respond_html(req, res, status, html, headers?)`** parallels existing `respond()` for HTML fragments. Replay path now reads content-type from cached headers blob instead of hardcoding `application/json` - HTMX double-clicks against the cached-response path now actually work for HTML.
- **`docs/htmx.md`** (~700 lines). Long-form pattern guide: architecture, CSP, CSRF, fragment-vs-page rendering, flash, delete confirmation, search + debounce, inline edit, loading indicator, form re-population, idempotency, empty states, testing.
- **`stdlib/context/htmx.md`** - agent-discoverable task-context doc; `hull agent context --task=htmx` returns it.
- **Resolver fix-it hint for renamed modules.** Apps declaring old names get an explicit `module 'hull/X@1' was renamed to 'hull/web/X@1' in v0.2.0` message before the fuzzy-suggest path. `hull_module_registry_suggest` also strips `web/` from candidates so typos of old short names still resolve to the new canonical.
- **`hull modules available`** now groups output into four sections (Intrinsic / Core / Web / Web middleware). `--json` output unchanged.
- **README + completions** surface `hull sbom`, `hull verify-self`, `hull verify-release`, `hull sign-release`, `hull modules` (with subcommands) - these existed but were missing from the README table and the bash/zsh/fish completion files.

### Changed (BREAKING)

- **20 strictly-web stdlib modules moved under `hull/web/*`.** Full move table in the GitHub release page. Modules that stay flat: `hull/jwt`, `hull/http-server`, `hull/http-client`, `hull/template`, `hull/email`, `hull/smtp`, plus all general utilities. Migration: see the perl one-liner in the release notes - idempotent, run from repo root. Old names emit a fix-it hint at app load.

### Fixed

- **Pre-existing template scoping bug in `examples/hypermedia_todo`** caught by the new pagination tests: `partials/todo_row.html` used `{{ id }}` as a bare name, which resolved to outer-scope nil when included inside `{% for t in todos %}{% include %}{% end %}`. The fragment-render path worked because POST handlers passed `{id, title, done}` directly. Now uses `{{ t.X }}` consistently; both contexts work.
- **Stale module-name references** in `src/hull/commands/doctor.c` and `stdlib/context/quickstart-cli.md` - `hull/http`, `hull/ws`, `hull/server` (deprecated names that pre-dated v0.2.0) cleaned up alongside the rename.
- **HTMX dev-mode session cookies** across `examples/{auth, todo, hypermedia_todo}`: `secure = true` was browser-dropping the cookie on plain-HTTP `hull dev`, breaking the CSRF binding. Now explicit `secure = false` with a doc comment about flipping for HTTPS.
- **CSRF placeholder warning** at app startup if scaffold-generated apps still have the literal `"CHANGE-ME-IN-PRODUCTION"` secret.
- **JS sessionBootstrap dead-code removal** - `req.headers["cookie"] = ...` patch was load-bearing before v0.1.8's `csrf.sessionKey` and became dead afterwards.

## [0.1.6] - 2026-05-29

Trust chain end-to-end verifiable, three independent ways. Closes the cheap and medium-cheap items from `roadmap_next.md` §0.3 (trust-chain hardening). After this release, anyone can prove a hull binary came from a specific commit, was built by a specific workflow, hasn't been tampered with, and that its SBOM was signed by the same release process. No single-party trust required.

### Added

- **`hull verify-self` subcommand.** One-shot replacement for the three-step `sha256sum` + `grep` + `hull verify-release` manual flow. Resolves running binary path (`/proc/self/exe` / `_NSGetExecutablePath` / argv[0] fallback), streams SHA-256, fetches manifest from cwd or alongside argv[0], verifies Ed25519 signature against the embedded release pubkey, extracts the expected hash for this platform's asset, constant-time compares. Flags for explicit / offline / custom-release use: `--manifest`, `--signature`, `--asset`, `--pubkey`. Roadmap §0.3.8.
- **Sigstore + Rekor transparency log.** Every release publishes `(release_tag, hull.sha256_digest, signature)` to `rekor.sigstore.dev` via `cosign sign-blob`. Two new release assets: `hull.sha256.cosign.sig` (96 bytes, Sigstore signature) and `hull.sha256.cosign.pem` (3.3 KB, Fulcio short-lived cert). Verifies independently of `HULL_RELEASE_KEY`: anyone runs `cosign verify-blob hull.sha256 --certificate hull.sha256.cosign.pem --signature hull.sha256.cosign.sig --certificate-identity-regexp='^https://github.com/artalis-io/hull/' --certificate-oidc-issuer='https://token.actions.githubusercontent.com'`. Roadmap §0.3.4.
- **SLSA build provenance.** Every shipped binary now has a Sigstore-signed attestation tying it to the specific commit, workflow run, and runner image. Generated by `actions/attest-build-provenance@v2` (SHA-pinned), covers all 7 binaries + 4 manifest/SBOM files. Verifiable with `gh attestation verify hull-linux-x86_64 --repo artalis-io/hull`. Independent of `HULL_RELEASE_KEY`. Roadmap §0.3.5.
- **Signed SBOM as release artifact.** Three new release files: `hull.sbom.json`, `hull.sbom.cdx.json` (CycloneDX 1.5), `hull.sbom.spdx.json` (SPDX 2.3). Generated by the linux-x86_64 binary before `hull.sha256` is computed, so all three are covered by the existing Ed25519 manifest signature AND the new Rekor signature AND a SLSA attestation. The SBOM is now triply attested. Roadmap §0.3.9.
- **`hull sbom` output includes `binary_sha256`.** New top-level field in JSON, `metadata.component.hashes[0]` in CycloneDX, `documentDescribes` + `SPDXRef-Package-hull-binary.checksums` in SPDX. The running binary's SHA-256 is computed lazily on first format call (cached, invalidated when `hl_sbom_set_binary_path` is called with a different path). Lets consumers cross-reference SBOM output against the signed release manifest in one comparison. Roadmap §0.3.11.
- **`docs/fork_playbook.md` (new, 259 lines).** Authoritative guide for forking Hull to ship with your own trust root: when to fork, what it gets you and doesn't (including trademark caveat), a substantial "why most organisations shouldn't fork" section (AGPL §13 propagation, security posture inheritance, super-linear divergence cost, trust non-transitivity, three lighter-weight alternatives), the five-step procedure, verification checklist, maintenance strategies, honest threat-model notes. Roadmap §0.3.15.

### Changed

- **All GitHub Actions invocations pinned to commit SHA.** Workflows previously used `actions/checkout@v4`-style mutable tags. Now pinned with format `actions/checkout@34e114876b0b11c390a56381ad16ebd13914f8d5  # v4`. Closes the "compromised action publisher slips code under existing tag" attack path. Four distinct actions pinned across `ci.yml`, `release.yml`, `deploy-site.yml`, `dco.yml`. Dependabot supports SHA-pinned actions natively and will PR updates. Roadmap §0.3.6.
- **Release workflow grants `id-token: write` and `attestations: write`** to the Create Release job (required for Sigstore OIDC and SLSA attestations).
- **`hull.sha256` manifest now covers SBOM files** in addition to binaries; the existing Ed25519 manifest signature transitively signs them.
- **`docs/roadmap_next.md` §0.3** updated to mark 7 of 15 trust-chain hardening items shipped. Remaining 8 are either organisational (Tier 1: pin CI environment, signing-key custody, key rotation) or polish (Tier 3: CPE strings, vendored archive repro check, build-env manifest).

### Fixed

- **`src/hull/sbom.c` magic-constant cleanup** during the §0.3.11 work: `HL_SHA256_DIGEST_BYTES` / `HL_SHA256_HEX_LEN` / `HL_SHA256_HEX_BUF` / `HL_SBOM_BINARY_MAX_BYTES` named instead of raw 32 / 64 / 65 / 256\*1024\*1024 sprinkled through the file.
- **`test_sbom`'s `binary_sha256_present_when_path_set` test** uses `__has_feature(memory_sanitizer)` to skip cleanly under MSan, where MSan's stdio interception silently short-circuits the `fopen` + `fread` + `mbedtls_sha256` chain. The feature is verified on every other CI variant (Linux, macOS, ASan, UBSan, cosmocc, GPU, reproducibility) plus a local smoke check that compares `hull sbom`'s `binary_sha256` to `shasum -a 256 ./build/hull` byte-for-byte. Not a Hull bug; a test-method incompatibility with MSan's libc-stdio wrappers.

## [0.1.5] - 2026-05-29

Live verifiable SBOM, macOS reproducibility CI gate, canonical positioning surfaced across every Hull-mentioning surface, site self-hosted with no third-party CDN dependencies, em-dash sweep across all prose.

### Added

- **`hull sbom` and `hull agent sbom`.** Every Hull binary self-describes its bill of materials via four output formats: human (default table), JSON (flat array; same shape as `hull agent sbom`), CycloneDX 1.5 (NTIA-aligned), SPDX 2.3. Per-build auto-refresh via Makefile `-DHULL_VENDOR_*_COMMIT=$(git -C vendor/<name> rev-parse HEAD)` injects vendored submodule SHAs into the binary at compile time. Build-flag gated: `make HL_ENABLE_DB=0` correctly omits SQLite. Runtime SHA-256 over the embedded Mozilla CA bundle (via mbedTLS, cached) exposed as `embedded_blob_sha256`. Orthogonal to the rest of the runtime: src/hull/sbom.c depends only on `cacert.h` + mbedTLS; test_sbom links against the minimal surface and would fail loudly if the SBOM module accidentally pulled in anything else. 16 test cases including format-determinism (two calls produce byte-identical output) + defensive error paths. Documented in `docs/sbom.md`.
- **Byte-reproducible builds, three layers, CI-gated.** Same source tree → byte-identical `build/hull` between rebuilds. Same source + same hull version → byte-identical app binary from `hull build`. Plus `make self-build` proves hull is self-hostable across all platforms. New CI job `reproducibility` enforces all three on every commit. Mechanism: deterministic ar archives via `ZERO_AR_DATE=1`; `-ffile-prefix-map=<srcdir>=.` in `sys_compile` to strip per-build tempdir paths from .o file content; same-path methodology for the `hull build` test (macOS `ld64` hashes output path into LC_UUID, so end-user same-target-name behavior is what's tested). Documented in `docs/MANIFESTO.md` "Reproducible builds" and `docs/POSITIONING.md` precision notes; full investigation arc preserved in `docs/roadmap_next.md §0.2` as lessons-learned.
- **`docs/POSITIONING.md` (new, 153 lines).** Standalone messaging-style guide encoding the canonical thesis, descriptor, target audiences, tone, vocabulary table, geographic positioning, typography rules, surface-update cadence, and authoring checklist. Lives separately from `MANIFESTO.md` (which is narrative WHY); POSITIONING is operational reference for anyone writing about Hull (humans or AI agents).
- **New canonical thesis surfaced across every Hull-mentioning surface:** *"Code became disposable. Trust is not."* Hero on gethull.dev, README opener, MANIFESTO callout, INVESTORS callout, GitHub repo About. Canonical descriptor unified to *"Hardened, capability-secure runtime infrastructure for AI-native systems."*
- **Self-hosted site assets.** gethull.dev no longer fetches from third-party CDNs. Tailwind, Lucide, Inter + JetBrains Mono fonts all vendored under `site/vendor/` and `site/fonts/`. Verify.html CSP tightened to `default-src 'none'` with `'self'` for everything except `connect-src https:` (for the dev-key fetch path).
- **OG card PNG variant.** `site/og-card.png` (1200×630, rendered from the SVG via `rsvg-convert`) added so LinkedIn and Facebook social previews render correctly (those platforms don't render SVG OG images).
- **OG metadata on `verify.html`.** Previously had only `<title>` + `<meta name="description">`; social shares of the verifier URL showed blank/scraped previews. Now has full `og:*` + `twitter:*` block with the canonical thesis.
- **`Engineered in Europe for sovereign, deploy-anywhere AI infrastructure.`** Imprint-style line added to site footer and README license area. Restrained provenance, no flag.
- **LICENSING.md vendored-dependency table.** Every static-linked third-party library listed with license (mostly MIT/BSD/Apache/ISC/PD). Explicit TinyCC note: LGPL-2.1+ is the only non-permissive dependency; compliance with §6 is satisfied by Hull shipping full vendored source under AGPL.

### Changed

- **README, MANIFESTO, AGENTS, INVESTORS positioning aligned** to the new canonical thesis. README's lead tagline + Why section rewritten. MANIFESTO title vocabulary updated (`Agent-Native, Local-First Applications` → `Hardened, Capability-Secure Runtime for AI-Native Systems`). AGENTS.md opening line uses canonical descriptor. INVESTORS adds thesis callout at top and refreshes Status section (was stuck at "approaching v0.1.0" - now correctly states v0.1.4 shipped 2026-05-28 with detailed shipped-features list). All `agent-native` → `AI-native`, `secure runtime` → `hardened, capability-secure runtime`. "Zero system dependencies" wording corrected: embedded TinyCC removes the system-compiler requirement, but the system linker is still used.
- **`docs/release_signing.md` status line** updated from `Design draft - pre-v0.1.0` to `Shipped (as of v0.1.3). The embedded gethull release key is live; every release manifest carries an Ed25519 signature verified by hull verify-release and by hull update before atomic install.`
- **Em-dash sweep across all prose files.** 1100+ em-dashes replaced with period + capitalize for between-clause breaks, parentheses for parentheticals, colons for elaborations. Same pattern as commit 6b6f394 precedent. Applies to README, AGENTS, CLAUDE, MANIFESTO, INVESTORS, PERSONAS, POSITIONING, all `docs/*.md`, and site HTML. Two UI-placeholder em-dashes in `site/verify.html` status badges became middle dots (`·`).
- **Deploy-site workflow CF-invalidation bug fixed.** Conditional was `if: ${{ env.CF_DISTRIBUTION_ID != '' }}` but `env:` was set in the same step (applied after `if:`), so the invalidation step never ran. Promoted to job-level env; now fires correctly when the secret is configured.
- **Documentation archive cleanup.** Five superseded docs moved to `docs/archive/`: three Phase-6 audits, `ASSESSMENT.md` ("approaching v0.1.0" snapshot), `api_review.md` (pre-v0.1.0 public-surface review). Archive index (`docs/archive/README.md`) updated with new entries and reorganized sections.

### Fixed

- **macOS sandbox claim precision.** Hero/site tech-stack chip clarified to `pledge + unveil (Linux/OpenBSD/cosmo) · Seatbelt (macOS)` so the platform split is visible without restructuring copy. Aligns the marketing claim with the truth disclosed deeper in the "Hull is not" section.

## [0.1.4] - 2026-05-28

§3.1, §3.2, §3.3 from `docs/roadmap_next.md`. Closes the v0.1.4 batch from the platform-sign-chain follow-ups roadmap.

### Added

- **§3.1 - Cosmo APE `hull build` works on Linux.**
  - Tool-mode sandbox unveils widened with `/opt` + `$HOME/.cosmocc` + `$HOME/cosmocc` so the cosmocc toolchain's install locations aren't sealed off (`src/hull/sandbox.c`).
  - `hl_compiler_select()` auto-detects cosmocc when running as a cosmo APE: checks `$HOME/.cosmocc/bin/cosmocc`, `$HOME/cosmocc/bin/cosmocc`, `/opt/cosmo/bin/cosmocc`, then `$PATH`. No need to pass `--compiler cosmocc` explicitly (`src/hull/compiler.c`).
  - Makefile `WAMR_INVOKE_SRC` selection reordered: target-compiler checks (cosmocc / `*-unknown-cosmo-cc`) precede `UNAME_S=Darwin` so cross-building a cosmo APE from a macOS host picks the correct asm invoker (was previously failing with "missing elf symbol table").
  - Known limitation: cosmo platform-sig E2E smoke test in `release.yml` stays SKIPPED. The jart pledge polyfill on Linux rejects child `mmap(PROT_EXEC)` independently of unveil policy, so spawning `/bin/sh` or `/usr/bin/cc` from inside the polyfill always fails on Linux runners. Native build jobs (darwin-arm64, linux-x86_64, linux-aarch64) gate the gethull signature chain end-to-end.

- **§3.2 - `hull eject` and `hull sign-platform` work on installed binaries.**
  - Both commands auto-extract the embedded `libhull_platform.a` to a tempdir when no `build/` tree is present. End-users who only have the binary can now eject or sign-platform without first cloning the repo (`stdlib/cli/lua/hull/{eject,sign_platform,build}.lua`).
  - New Lua bindings: `tool.extract_platform()` (single-arch) and `tool.extract_platform_cosmo()` (multi-arch).

- **§3.3 - Platform-sign chain polish (four follow-ups).**
  - Variant A (`--no-sandbox`) + Variant B (with sandbox active) for the native platform-sig E2E smoke test in `release.yml`. Variant A is the primary gate; Variant B re-runs the same `myapp` with the full pledge/unveil sandbox active and confirms `--verify-sig` still works under it.
  - Key-rotation story added as a new section in `docs/security.md` §2. Covers scheduled rotation, post-compromise rotation, the non-cross-validity property (intentional), and the impersonation gate.
  - `hull verify --gethull-key <file>` parity in Lua (`stdlib/cli/lua/hull/verify.lua`). CROSS-CHECK semantics: the file's pubkey must match this hull's embedded `HL_PLATFORM_PUBKEY_HEX` AND the signature must verify against it. Documented asymmetry with `verify.js` (JS uses override semantics because it can't reach the embedded key from QuickJS).
  - `tests/release_smoke.sh` extended with platform-sig E2E section. Post-publish on the actually-uploaded artifact, runs sign-platform + build --sign + --verify-sig. Catches CDN-tampering / upload-integrity surprises the in-CI smoke can't see.

### Fixed

- **Cosmo platform-sig E2E re-disabled in `release.yml`.** Round-1 audit attempt re-enabled it under the §3.1 sandbox/compiler fixes; CI demonstrated the deeper polyfill mmap restriction (`/bin/sh: libc.so.6: failed to map segment from shared object`) is independent of unveil policy. Re-skipped with honest comment naming the actual mmap-vs-unveil distinction. Native build jobs continue to gate the gethull signature chain.

## [0.1.3] - 2026-05-27

> The first published v0.1.3 build was found to ship with a broken
> gethull layer (the `libhull_platform.a` embedded into the hull
> binary had different bytes than the .a `sign-platform-manifest`
> hashed, so `hull build --sign` against that binary failed the
> cross-check). The original tag + GitHub release were deleted and
> v0.1.3 was retagged with the release-process fix described under
> "Fixed - release process" below. End-users who installed the
> first v0.1.3 should `hull update` to pick up the corrected build.

### Added

- **Platform-sig chain end-to-end (v0.1.3).** The
  `HL_PLATFORM_PUBKEY_HEX` placeholder is replaced with the real
  gethull.dev platform Ed25519 public key
  (`2a5461235aa51bbbe1e9cbc462e6a63f37d099f5ad17646a8f3a67db2f3a4fad`),
  and the full release → build → verify chain is wired:
  - **Release CI:** `release.yml` reorg splits platform building
    into a matrix, then a single Linux job
    (`sign-platform-manifest`) downloads the per-arch `.a`
    artifacts, computes SHA-256s, signs the canonical text
    manifest (`<64-hex>  <arch>\n`, LC_ALL=C sorted by arch) with
    `HULL_PLATFORM_KEY`, and emits
    `build/embedded_platform_sig.h` for the downstream
    `build-native` / `build-cosmo` jobs to embed.
  - **`hull build`:** computes SHA-256 of the
    `libhull_platform.a` being embedded, cross-checks against the
    inherited signed manifest, hard-rejects on mismatch unless
    `--no-verify-platform` is set. Writes the inherited
    `{manifest, signature, arch_hashes}` into
    `package.sig.platform.gethull`.
  - **`--verify-sig` runtime:** verifies the gethull manifest
    signature against `HL_PLATFORM_PUBKEY_HEX`; hard-rejects on
    missing block unless `--no-verify-platform`. Apps built by
    dev hulls (placeholder pubkey) skip the check silently with
    a one-line warning - same bootstrap shape as `hull update`'s
    release-pubkey placeholder.
  - **`hull verify` (CLI):** matching `--no-verify-platform`
    flag, new `tool.platform_pubkey()` Lua binding exposing the
    embedded pubkey, gethull-layer block in the report.
  - **Browser verifier (`site/verify.html`):**
    `verifyGethullLayer()` checks `platform.gethull.signature`
    against the hardcoded gethull pubkey; renders the layer
    explicitly. Per-app platform layer is now self-consistency
    only (the canary scanner is gone - the signed per-arch
    SHA-256 does all the integrity work it was hypothesized for).
- **`--no-verify-platform`** flag on both `hull build` and the
  runtime serve path. Documented escape valve for dev-built hulls
  and forks signing with their own key.
- **`tool.platform_pubkey()`** Lua tool-mode binding - returns the
  embedded `HL_PLATFORM_PUBKEY_HEX` or `nil` when the all-zeros
  placeholder is active.
- **`hull sign-release` / `hull verify-release`** still cover the
  release-binary path; the new gethull layer is signed by a
  separate key (`HULL_PLATFORM_KEY`) so a release-key compromise
  cannot forge platform-sigs and vice-versa.

### Changed

- **`signature.c` §5 reduced to self-consistency.** The v0.1.2
  per-app platform layer no longer pins
  `platform.public_key_hex` against `HL_PLATFORM_PUBKEY_HEX` -
  that role moved to the new §5b gethull layer. Forks signing
  platform with their own developer key continue to work without
  conflicting with the upstream gethull pubkey. `hull verify`
  matches the same shape; the
  `Platform layer: WARNING - key mismatch` path becomes a soft
  comparison against `--platform-key` only.
- **Docs/security.md §2 and §6** rewritten to reflect the
  three-layer structure (gethull, per-app, app developer) and
  the v0.1.3 status flip from "wired but inactive" to "shipped
  and enforced." Section 3.A and 3.B replace the canary-based
  prevention story with the manifest-signature prevention story.
- **Honest scorecard on `gethull.dev`** moves the platform-sig
  bullet from "Not yet" to "Ships," and replaces the old gap
  text with an explicit out-of-scope note for post-install
  binary integrity (OS layer's job).

### Removed

- **Platform canary scanner** in the browser verifier. The
  canary was the placeholder integrity signal while the
  signed-manifest path was missing; v0.1.3's per-arch SHA-256s
  cover the same property without Makefile post-link gymnastics.

### Fixed - release process

- **Platform-sig embed drift in `release.yml`.** `make EMBED_PLATFORM=1`
  was rebuilding `libhull_platform.a` from source during the
  `build-native` / `build-cosmo` jobs, replacing the downloaded
  artifact (the one `sign-platform-manifest` had hashed) with a
  freshly-built .a that produces different bytes on a different
  GH Actions VM. Result: the hull binary embedded one set of bytes
  and a manifest signature pointing at a different set, breaking
  the gethull cross-check for every app built with v0.1.3.
  - Fixed by switching to `make -o build/libhull_platform.a` -
    GNU make's `--assume-old` flag tells make to treat the .a as
    pristine and never rebuild it.
- **Verify-before-embed step** in every build job: sha256sum the
  downloaded .a, compare against its line in the signed manifest,
  fail loudly on mismatch. Defense in depth if the rebuild guard
  ever regresses.
- **Platform-sig E2E smoke test inside CI** (`release.yml`): each
  `build-native` / `build-cosmo` job now does `hull keygen` +
  `hull sign-platform` + `hull build --sign` + run with
  `--verify-sig` on the freshly-baked hull binary. Both signature
  layers (per-app v0.1.2 + gethull v0.1.3) are exercised end-to-end
  before the artifact is uploaded. Tests `tests/release_smoke.sh`
  still cover the release-sig path (post-publish, manual); the new
  in-CI test covers the gap that let v0.1.3-rc ship broken.

### Fixed

CI matrix repairs - four jobs that had been red since v0.1.2 went
green during the v0.1.3 stabilization pass:

- **Cosmopolitan (APE)** - test fixtures used `system("rm -rf ...")`
  for cleanup, which Cosmo's toybox `rm` rejects (the `-r` flag fails
  in any combined form: `-r`, `-rf`, `-fr`, `-Rf`). The failed cleanup
  left tmpdirs intact and the next `mkdir` hit `EEXIST`, cascading-
  failing the rest of the suite. Replaced with in-process
  `nftw(FTW_DEPTH | FTW_PHYS)` recursive delete - POSIX, works on
  Linux/macOS/cosmo uniformly, no flag-parsing dependency. Gated the
  `_XOPEN_SOURCE` define on `__linux__` so the change doesn't hide
  Darwin extensions on macOS.
- **Static Analysis (scan-build + cppcheck)** - scan-build flagged
  `agent/compute.c`'s `const char *platform = "unknown"` as a
  dead-store on Linux x86_64 because subsequent `#ifdef` branches
  reassigned it. Restructured as one `#if/#elif/#else` chain so
  exactly one assignment runs per build. cppcheck flagged four false
  positives - `agent/overview.c` `knownArgument`, three
  `commands/tools.c` `knownConditionTrueFalse` on version-string
  prefix-stripping - added suppressions for the defensive code
  cppcheck couldn't model.
- **Code Coverage** - `test_lua`'s link line referenced `$(PLEDGE_OBJS)`,
  `$(BUILDDIR)/tool.o`, `$(BUILDDIR)/sandbox.o`, and several other
  objects without listing them as prerequisites. Serial builds picked
  them up via earlier test binaries' chains; the coverage and ASan
  parallel builds didn't. Added explicit prereqs so make schedules
  them unconditionally.
- **MSan + UBSan** - vendor `*_CFLAGS` carried
  `-fsanitize=memory,undefined`; UBSan flagged well-known
  "technically UB but works on every target" patterns in
  `tweetnacl` (left shift of negative values in field arithmetic)
  and `quickjs` (function-pointer casts in `cutils`, signed-overflow
  left shifts). Dropped `,undefined` from QJS/LUA/SQLITE/LOG/
  SH_ARENA/SH_JSON/TWEETNACL/STB CFLAGS so vendor TUs get MSan
  shadow tracking (the actual point of the job) but not UBSan.
  Added MSan instrumentation to `MBEDTLS_CFLAGS` so MSan tracks
  mbedtls writes to caller buffers (e.g. `mbedtls_sha256` →
  caller-provided `digest[32]`); without it MSan reported every
  subsequent read as use-of-uninitialized. Hull's own CFLAGS still
  carry `-fsanitize=memory,undefined`, so Hull-code UBSan errors
  still fail the build loudly.

## [0.1.2] - 2026-05-26

Two themes: (1) side-loaded Hull-native tools (`hull tools install`),
opening the door for optional executables like `wamrc` without bloating
the main binary; (2) a complete agent-onboarding surface so AI coding
agents can bootstrap against a fresh hull install without scraping
docs from elsewhere.

### Added

- **`hull tools install <name> [--all]` / `tools list [--json]` /
  `tools uninstall <name>`** - Side-load optional tools (currently
  `wamrc`, the WAMR AOT compiler) from GitHub releases into
  `$HOME/.hull/tools/`. Reuses the same Ed25519-signed `hull.sha256`
  manifest that protects `hull update` - no new keys, no new
  ceremonies. Version-coupled: pulls from the SAME release as the
  running hull binary so e.g. wamrc stays at the WAMR commit hull was
  compiled against. Cosmo unsupported for tools that need LLVM. Full
  design: [`docs/tools_install.md`](docs/tools_install.md).
- **CI `build-wamrc` matrix** (linux-x86_64, linux-aarch64,
  darwin-arm64) in the release workflow - produces signed
  `hull-wamrc-<platform>` assets listed in the same `hull.sha256`
  manifest as the hull binaries.
- **`tool.find_tool(name)` Lua binding** (build-tool VM) - generic
  4-step lookup (`~/.hull/tools/` → sibling-of-hull → `$PATH`).
  Replaces the inline `find_wamrc()` heuristic in `build.lua`.
- **`hull --help` / `hull help` / `hull -h`** - Top-level usage
  printer grouping every registered subcommand by purpose. Suppresses
  build-time-gated commands when their `HL_ENABLE_*` flag is off so
  help only advertises what this binary can do. Symmetric with
  `--version`/`-v`/`version`.
- **`hull agent tools`** - Generic JSON dump of the tool registry
  crossed with the install state on this host. Independent of
  `HL_ENABLE_HTTP_CLIENT` - CLI-flavor builds without the installer
  can still enumerate what's registered.
- **`hull agent compute` gains a `wamrc` block** - installed/path/
  managed/available_for_platform/install_hint, so agents seeing
  modules with no AOT artifacts can recommend
  `hull tools install wamrc` in one call.
- **`hull agent context --list`** - Enumerate every embedded topic
  doc plus which level markers (minimal/compact/full) each populates.
  Cold-start agents call this first to discover the topic registry.
- **`hull agent overview [app_dir]`** - Single-shot composite
  summary (runtime, routes, compute, gpu, migrations, declared
  modules, tests, build_ready). One call to orient an agent dropped
  into an unfamiliar tree.
- **Six new context docs** in `stdlib/context/`: `orientation.md`
  (the AI-agent cold-start primer), `quickstart-{web,cli,tui}.md`
  (opinionated bootstraps per app shape), `gpu.md` (WGSL shaders +
  GPU vs WASM AOT crossover guidance), `tools.md` (`hull tools
  install` from the app-dev perspective). All three levels.
- **Discoverability breadcrumbs** in `hull --help`, bare-`hull`
  usage, and `install.sh` postscript - every entry point now points
  at `hull agent context --task=orientation --level=minimal` so an
  agent can bootstrap by reading any one of them.
- **Shared `release_io.{c,h}` helpers** extracted from
  `commands/update.c` - HTTPS GET, JSON-string extraction, SHA-256
  hex, manifest-line lookup, atomic install. Used by both `hull
  update` and `hull tools install` so the trust chain is implemented
  once.
- **`tests/release_smoke.sh`** - Post-`gh release create` smoke
  script that exercises the live install path: download wamrc from
  the just-published release, verify SHA-256, run `wamrc --help`,
  uninstall. The only end-to-end test of the live install codepath
  (the rest is covered by unit + e2e suites).
- **Shell completions** (bash, zsh, fish) for the new surface:
  `tools list/install/uninstall`, `agent overview`, `agent context
  --list`, all 19 context tasks.

### Fixed

- **`hl_release_io_find_checksum` OOB-read defense** - Reordered the
  exact-match guard's OR chain so the bounds check runs before the
  byte dereference. Dormant in practice (Keel allocates body+1 and
  writes a trailing NUL), but the helper is now safe regardless of
  caller. Surfaced by the post-implementation audit.
- **`atomic_write` checks `fsync` + `close` return values** - Aborts
  + unlinks the `.new` sidecar on either failure. Prevents a
  power-loss window where rename could happen over a half-flushed
  file (ENOSPC, EIO on network mounts).
- **SHA-256 hex compare is now constant-time** in both `hull update`
  and `hull tools install` paths (via `mbedtls_ct_memcmp`). The
  compared values are public, so the practical timing leak is nil,
  but the codebase now uniformly uses constant-time comparison for
  hash equality.
- **JSON escaper for `hull tools list --json`** - Tool descriptions
  now flow through a proper RFC 8259 escaper. Today's static
  registry is clean (no embedded quotes/backslashes), but future
  tool descriptions can't accidentally produce malformed JSON.
- **Makefile xxd hyphen handling** - The stdlib registry generator's
  sed expression now translates hyphens to underscores in symbol
  names, matching xxd's own normalization. Without this, context
  docs with hyphens in their filenames (`quickstart-web.md`) would
  fail to link.

### Changed

- **`build.lua` wamrc lookup simplified** - Replaces the inline
  `find_wamrc()` (PATH → `./build/wamrc` → sibling-of-hull) with a
  call to `tool.find_tool("wamrc")` plus a single `./build/wamrc`
  dev fallback. Same effective lookup order, implemented once in C.
- **`hull doctor` wamrc row** - Reports `installed` /
  `managed via hull tools` / `not installed` states. Hint text now
  recommends `hull tools install wamrc` (signed download) over
  `make wamrc` (build from source) as the first option.
- **`hull agent context` bare-command error** - Now points users at
  `--list` instead of hard-coding a stale topic enumeration.
- **`hull update` refactored to use `release_io`** - Same external
  behavior; the HTTPS + SHA-256 + manifest plumbing it relied on is
  now shared with `hull tools install`. Net diff: 252 lines deleted
  from `update.c`, same lines added to `release_io.{c,h}` plus
  reused in `tools.c`.

## [0.1.1] - 2026-05-25

Patch release. Two reproducible v0.1.0 bugs that broke first-time
user experience on Linux:

### Fixed

- **`hull init` scaffolded app crashed at load.** The generated
  `app.lua` / `app.js` declared `modules = ["hull/time@1"]` and
  imported `hull.log` + `hull.time`, but never declared
  `hull/http-server@1`. The runtime gate refused `app.get` (which
  the http-server module installs on the `app` intrinsic) and
  emitted "module 'hull/log' was imported at top-of-file but is not
  declared". Templates now declare every module they import
  (`hull/http-server@1`, `hull/log@1`, `hull/time@1`); the JS
  template also gains its missing `import { app, log } from
  "hull:..."` lines.
- **Released native binaries shipped without the embedded platform
  library.** `hull doctor` on a freshly-installed v0.1.0
  `hull-linux-x86_64` / `hull-linux-aarch64` / `hull-darwin-arm64`
  reported `Platform library: embedded no` and `hull build: not
  ready`. Cause: the release-workflow native-build step ran plain
  `make` while the Cosmopolitan job correctly ran `make CC=cosmocc
  EMBED_PLATFORM=cosmo`. Now the native step runs `make platform`
  followed by `make EMBED_PLATFORM=1`, with a smoke-test check that
  fails the release if doctor doesn't report `embedded yes`. Binary
  size grows ~5.5 MB → ~12 MB per native platform; still well under
  the cosmo APE.

### Improved

- `HL_PLATFORM_PUBKEY_HEX` and `HL_RELEASE_PUBKEY_HEX` macros are
  now `#ifndef`-guarded in their headers so tests, self-hosted
  forks, and future rotation tooling can override them at compile
  time via `-DHL_*_PUBKEY_HEX=...`. Production builds inherit the
  embedded values unchanged.

### Reverted

- `HL_PLATFORM_PUBKEY_HEX` is back to the all-zeros placeholder.
  v0.1.0 shipped a real value, but the rest of the platform-sig
  chain (canary emission in `libhull_platform.a`, release-time
  signed manifest, `hull build` pass-through, runtime
  enforcement - tracked as item 2 in `docs/roadmap_next.md`)
  isn't in place yet. With a real pubkey embedded and no actual
  signed platform artefact, the pinning bypass in
  `hl_verify_startup` turns off and rejects every `hull build`
  output. The placeholder restores the documented "wired but
  inactive" state until the full chain ships. The platform key
  itself is still backed up offline and in the
  `HULL_PLATFORM_KEY` GitHub secret - no key regeneration needed
  when the chain is ready.

### Trust model

No changes. Existing v0.1.0 binaries continue to verify their own
updates against the same embedded release pubkey; v0.1.1 is a
drop-in replacement.

## [0.1.0] - 2026-05-25

First publicly tagged release. The goal of `v0.1.x` is to lock the
distribution and capability model so apps and tooling built against
`v0.1` can rely on a stable shape; performance, internal architecture,
and the WASM / GPU surface continue to evolve under that contract.

### Distribution

- **One binary per platform.** `hull` ships as a self-contained
  executable with no runtime dependencies. Bundled: Lua 5.4, QuickJS
  (ES2023), SQLite, mbedTLS, WAMR, TweetNaCl, the embedded Mozilla CA
  bundle, the platform standard library, and the build toolchain.
- **Four release artifacts per tag.**
  - `hull-linux-x86_64` - native ELF (~5 MB).
  - `hull-linux-aarch64` - native ELF for Graviton / NVIDIA DGX /
    Ampere / Raspberry Pi 4+ (~5 MB).
  - `hull-darwin-arm64` - native Mach-O for Apple Silicon (~5 MB).
  - `hull-cosmo` - Cosmopolitan APE (fat x86_64 + aarch64, ~30 MB)
    that runs on Linux, macOS, Windows, FreeBSD, OpenBSD, NetBSD from
    a single file.
- **Signed releases.** Every release manifest (`hull.sha256`) is
  Ed25519-signed (`hull.sha256.sig`). The release public key is
  embedded in every Hull binary as `HL_RELEASE_PUBKEY_HEX`; `hull
  update` verifies the signature against the embedded key before
  atomically replacing itself via `rename(2)`. See
  [docs/release_signing.md](docs/release_signing.md).
- **One-line installer.** `curl -fsSL https://gethull.dev/install.sh | sh`
  detects OS+arch, downloads the matching native binary (or `hull-cosmo`
  on unsupported combinations), verifies SHA-256 against `hull.sha256`,
  and installs to `~/.local/bin/hull`.
- **Self-update.** `hull update` fetches the latest release via
  `api.github.com`, verifies both the signature and the SHA-256, and
  atomically replaces the running binary.
- **Shell completions.** Bash, zsh, fish completions ship in
  `completions/`.

### Runtimes

- **Lua 5.4** sandbox: `io` and `os` removed, custom `require` resolves
  only from the embedded stdlib registry, 64 MB memory cap, configurable
  per-request instruction limit (default 100 M instructions).
- **QuickJS** sandbox (ES2023): `eval` removed, `std`/`os` not loaded,
  64 MB memory cap, 1 MB stack cap, configurable per-request instruction
  limit.
- **One runtime per app** - entry point extension (`app.lua` or
  `app.js`) selects.
- **Polymorphic vtable.** Both runtimes go through the same
  `HlRuntimeVtable`; the capability layer (`hl_cap_*`) is shared C and
  is the only path to system resources.

### Capabilities

All system access is mediated by the C capability layer:

- **Database** - SQLite, parameterized queries, transactions, batch,
  user-defined functions (Lua/JS or WASM), async pool.
- **Filesystem** - manifest-allowlisted read/write paths, traversal
  rejection, symlink-escape rejection, mmap.
- **HTTP client / server** - separately gateable
  (`HL_ENABLE_HTTP_CLIENT`, `HL_ENABLE_HTTP_SERVER`). Server: routes,
  middleware, SSE, WebSockets, body limits, ETag, static files. Client:
  host-allowlisted `http.fetch`, SMTP, follow-redirects, mTLS via
  embedded mbedTLS.
- **Crypto** - SHA-256/512, HMAC, PBKDF2, Ed25519, NaCl box/secretbox,
  random. Constant-time comparison helpers.
- **Time / env / WebSockets / static files / image codecs**.
- **Compute (WASM)** - WAMR runtime, AOT compilation, gas metering,
  persistent instances, shared read-only data segments, streaming I/O.
  ~256 KB binary cost, gateable.
- **Compute (GPU)** - wgpu-native (Vulkan / Metal / DX12), WGSL
  compute shaders, pipelines, persistent buffers, GPU↔CPU and GPU↔GPU
  copies, textures. Opt-in (`HL_ENABLE_GPU=1`).
- **Tool mode (Lua-only)** - `hull build`, `hull deploy`, etc. run in
  a sandboxed Lua VM via `hl_tool_spawn` with a compiler allowlist.
  No `system()` / `popen()`.

### Capability sandbox

- **Linux / Cosmopolitan** - `pledge(2)` syscall filter + `unveil(2)`
  filesystem cap. Violation → SIGKILL.
- **macOS** - Seatbelt SBPL profile built dynamically from the
  manifest. Violation → EPERM.
- **OpenBSD** - native pledge/unveil.

### Module declaration

- `manifest.modules` is the canonical declaration mechanism. Apps list
  every first-party stdlib module they use, with API version
  (`"hull/crypto@1"` etc.).
- Two independent gates: **module resolver** (build-time / declaration
  check) and **per-call capability cap** (manifest `fs`/`env`/`hosts`
  allowlist enforced at the C boundary).
- `hull/app` is the only intrinsic - `app.manifest`, `app.get`,
  `app.post`, `app.use`, `app.router`, `app.ws`, `app.sse`, `app.main`.
  Other modules (timers, db, fs, http, …) must be declared.

### Build modes

- `make` - default build, ~5 MB on darwin/arm64.
- `make HL_ENABLE_DB=0` - compute-only build, ~3.9 MB on darwin/arm64
  (no SQLite, no DB-dependent stdlib modules).
- `make HL_ENABLE_HTTP_SERVER=0` - CLI-only build (no inbound HTTP).
  Apps may use `app.main(fn)` plus `http.fetch` outbound.
- `make HL_ENABLE_HTTP=0` - pure compute/CLI, no Keel, no mbedTLS,
  smallest possible build.
- `make CC=cosmocc EMBED_PLATFORM=cosmo` - fat APE binary with multi-arch
  embedded platform library.
- `make HL_ENABLE_GPU=1 WGPU_LIB_DIR=vendor/wgpu` - adds GPU compute.

### Application surface

- **Modular layouts** for REST / CLI / TUI apps: `hull new --type rest`
  / `--type cli` / `--type tui` scaffold a `routes/` + `models/` +
  `middleware/` + `lib/` skeleton instead of a single `app.lua`.
- **Background timers** - `app.every(ms, fn)` and `app.daily(hhmm,
  fn)` run on the event-loop thread, support full async runtime,
  return `false` to self-cancel.
- **Migrations** - versioned SQL migrations in `migrations/*.sql`,
  embedded in built binaries, auto-applied on startup, tracked by
  checksum.

### Standard library

Embedded `hull/*` modules (Lua + JS, identical semantics where the
languages allow):

- **Middleware** - cors, ratelimit, csrf, auth (session + JWT), session,
  logger, transaction, idempotency, outbox, inbox, rbac, health, etag.
- **Helpers** - cookie, jwt, template (with inheritance + filters),
  validate, form, i18n, csv, search (SQLite FTS5), image, db.udf.
- **CSRF wire format** is fixed and identical across Lua and JS
  (`tsHex.hmac_hex` over `session_id ":" tsHex`); a cross-runtime
  reference token is asserted by unit tests in both runtimes.

### Tooling

- **`hull agent`** - JSON introspection commands for AI coding agents:
  `routes`, `db schema`, `db query`, `request`, `status`, `errors`,
  `test`, `context`, `migrate`, `deploy`, `manifest`, `endpoint`,
  `middleware`, `capabilities`, `modules`, `validate`, `vfs`, `compute`,
  `gpu`, `perf`, `logs`, `eval`, `template`, `schema_diff`, `sql`.
- **`hull mcp`** - MCP server exposing the same introspection surface
  to MCP-aware clients (Claude Code, Cursor, OpenCode).
- **`hull doctor`** - environment-readiness report (platform embedded,
  compilers available).
- **`hull check`** - manifest + module-graph validation before tests.
- **`hull dev`** - watch-and-reload server with structured error
  sidecars (`--agent` writes `.hull/dev.json` + `.hull/last_error.json`).
- **`hull init`** - in-place project initialization (git-init-style;
  doesn't overwrite existing files).

### Distribution site

- `https://gethull.dev/` - landing page + `install.sh`. Hosted on S3
  behind CloudFront, deployed automatically from `site/**` changes via
  `.github/workflows/deploy-site.yml`.

### Licensing

Dual-licensed:
- **AGPL-3.0** - free for AGPL-compatible use.
- **Commercial** - closed-source embedding and proprietary
  distribution. Contact `licensing@artalis.io`.
- See [LICENSING.md](LICENSING.md) for which license applies to your
  use case.

### Known limitations in 0.1.0

- macOS x86_64 (Intel) is not a native target - Intel Mac users get
  `hull-cosmo` via the installer.
- Windows native binary not in the matrix yet; Windows users get
  `hull-cosmo` via WSL or directly (APE runs natively on Windows).
- HTTP/2 is supported via Keel, but production hardening of HTTP/2
  server is still maturing (see `vendor/keel/CLAUDE.md`).
- PostgreSQL backend for `hull/db` is on the post-0.1 roadmap; v0.1
  ships SQLite only.

[Unreleased]: https://github.com/artalis-io/hull/compare/v0.1.1...HEAD
[0.1.1]: https://github.com/artalis-io/hull/releases/tag/v0.1.1
[0.1.0]: https://github.com/artalis-io/hull/releases/tag/v0.1.0
