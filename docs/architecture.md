# Hull. Architecture

## System Layers

```
┌─────────────────────────────────────────────────────┐
│  Application Code (Lua/JS/WASM)                     │  ← Developer writes this
├─────────────────────────────────────────────────────┤
│  Hull Standard Library (stdlib/)                    │  ← Pre-built, signed
│  hull.json, hull.build, hull.verify, etc.           │
├─────────────────────────────────────────────────────┤
│  Hull Runtimes (Lua 5.4 + QuickJS)                 │  ← Sandboxed interpreters
│  Custom allocators, blocked globals, gas metering   │
├─────────────────────────────────────────────────────┤
│  Hull Capability Layer (src/hull/cap/)              │  ← C enforcement boundary
│  fs, db, crypto, time, env, body, http, tool, test  │
├─────────────────────────────────────────────────────┤
│  Hull Core (src/hull/)                              │  ← Manifest, sandbox, sig, VFS
│  manifest.c, sandbox.c, signature.c, vfs.c, main.c  │
├─────────────────────────────────────────────────────┤
│  Keel HTTP Server (vendor/keel/)                    │  ← Event loop + routing
│  epoll/kqueue/poll, router, connection pool          │
├─────────────────────────────────────────────────────┤
│  Kernel Sandbox                                     │  ← OS enforcement
│  pledge + unveil (Linux seccomp/landlock, Cosmo)    │
├─────────────────────────────────────────────────────┤
│  Operating System                                   │
└─────────────────────────────────────────────────────┘
```

Each layer only talks to the one directly below it. Application code cannot bypass the capability layer to reach the kernel or filesystem.

---

## 1. Keel HTTP Server

Keel (`vendor/keel/`) is an independent C11 HTTP server library. Hull uses it as the transport layer.

**What Keel provides:**
- Event loop backends: epoll (Linux), kqueue (macOS), poll (universal POSIX fallback)
- HTTP/1.1 parsing via llhttp (pluggable parser vtable)
- Route matching with `:param` extraction
- Middleware chain (method + pattern filtering)
- Pre-allocated connection pool with state machine + timeout sweep
- Response builder: buffered (writev), sendfile, or streaming chunked
- Body reader vtable: pluggable readers for multipart, buffered, etc.
- TLS transport vtable (bring-your-own backend)
- HTTP client connection pooling (keep-alive reuse by host:port:tls)
- Automatic redirect following (3xx, up to 10 hops, RFC 7231)
- Pluggable response compression (gzip via miniz)
- Server stats API (`kl_server_stats`)

**What Keel does NOT do:**
- No application logic
- No database
- No sandboxing
- No scripting runtime

Hull registers routes and handlers with Keel's router, then runs Keel's event loop.

---

## 2. Hull Core

### Entry Point (`main.c`)

The server startup sequence:

1. Parse CLI flags (`--port`, `--db`, `--verify-sig`, `--runtime`, etc.)
2. Initialize allocator (default stdlib wrapper via `KlAllocator`)
3. Open SQLite database
4. Initialize Keel server (`kl_server_init`)
5. Select runtime (Lua or QuickJS) based on entry point extension
6. Initialize runtime with config (heap limit, stack limit)
7. Load and evaluate the app (`rt->vt->load_app`)
8. Verify app signature if `--verify-sig` provided
9. Wire routes from runtime into Keel router (`rt->vt->wire_routes_server`)
10. Extract manifest from runtime (`rt->vt->extract_manifest`)
11. Create client connection pool (if `hosts` declared)
12. Initialize compression config (gzip via miniz, unless `--no-compress`)
13. Register CORS middleware (if manifest declares `cors`)
14. Apply kernel sandbox. Always active, scoped by manifest (`hl_sandbox_apply`)
15. Run Keel event loop

### Manifest Extraction (`manifest.c`)

The manifest declares what the app needs:

```lua
app.manifest({
    fs = { read = {"data/"}, write = {"data/uploads/"} },
    env = {"PORT", "DATABASE_URL"},
    hosts = {"api.stripe.com"},
    cors = {
        origins = {"https://myapp.com"},
        methods = "GET, POST, PUT, DELETE",
        credentials = true,
        max_age = 86400,
    },
})
```

Extraction reads the stored manifest table from the runtime:
- **Lua:** `__hull_manifest` in Lua registry → `hl_manifest_extract()`
- **QuickJS:** `globalThis.__hull_manifest` → `hl_manifest_extract_js()`

Result: `HlManifest` struct with up to 32 entries per category (`fs_read`, `fs_write`, `env`, `hosts`), optional `csp` policy string, and optional `cors` configuration (origins, methods, headers, credentials, max_age).

`app.manifest()` is **one-shot** (calling it a second time raises a runtime error. The manifest is extracted into a C struct during startup, capabilities are wired from that struct, and the kernel sandbox is sealed. After sealing, the runtime-side registry key is irrelevant) C-level configs and kernel restrictions are immutable.

### Content-Security-Policy (CSP)

Hull injects a `Content-Security-Policy` header on every `res:html()` / `res.html()` response at the C level. This is wired from `HlRuntime.csp_policy` into the Lua and JS response bindings.

**Default policy** (always active unless explicitly disabled):
```
default-src 'none'; style-src 'unsafe-inline'; img-src 'self'; form-action 'self'; frame-ancestors 'none'
```

**Configuration via manifest:**
- No `app.manifest()` → default CSP (secure by default)
- `app.manifest({})` → default CSP
- `app.manifest({ csp = "custom-policy" })` → custom policy
- `app.manifest({ csp = false })` → CSP disabled (opt-out)

CSP is injected in `lua_res_html()` (`runtime/lua/bindings.c`) and `js_res_html()` (`runtime/js/bindings.c`). Non-HTML responses (`res:json()`, `res:text()`) do not receive CSP headers.

### Sandbox Application (`sandbox.c`)

After manifest extraction, `hl_sandbox_apply()` always locks down the process (even without `app.manifest()`):

| Step | Action | Effect |
|------|--------|--------|
| 1 | `unveil(path, "r")` for each `fs.read` path | Filesystem read-only |
| 2 | `unveil(path, "rwc")` for each `fs.write` path | Filesystem read-write |
| 3 | `unveil(db_path, "rwc")` for SQLite | Database access |
| 4 | `unveil(NULL, NULL)` | Seal. No more paths can be added |
| 5 | `pledge("stdio inet rpath wpath cpath flock [dns]")` | Syscall filter |

After sealing, any attempt to access undeclared paths triggers SIGKILL (Linux/Cosmo) or returns ENOENT.

The sandbox is **always applied**, even if `app.manifest()` is not called. An app without a manifest is sandboxed identically to `app.manifest({})`. Only the database file and TLS certificate paths are accessible.

### Virtual Filesystem (`vfs.c`)

All embedded file lookups go through the unified VFS module. Two `HlVfs` instances are created at startup:

- **`app_vfs`**. Sorted `hl_app_entries[]` + `app_dir` for filesystem fallback. Used by static serving, templates, migrations, app modules, signature verification.
- **`platform_vfs`**. Sorted `hl_stdlib_entries[]`, no filesystem fallback. Used by Lua/JS stdlib module loading.

The VFS provides O(log n) binary search (`hl_vfs_find`) for exact lookups and prefix queries (`hl_vfs_prefix`) for discovering all entries under a path like `migrations/` or `static/`. Entry arrays must be sorted by name in C `strcmp` order at build time.

### Signature Verification (`signature.c`)

Dual-layer Ed25519 signature system:

**Platform layer (inner):** Signed by gethull.dev. Proves the platform library is authentic.
- Payload: `canonicalStringify(platforms)` (per-arch hashes + canary)
- Key: Hardcoded `HL_PLATFORM_PUBKEY_HEX` (overridable via `--platform-key`)

**App layer (outer):** Signed by the developer. Proves the app hasn't been tampered with.
- Payload: `canonicalStringify({binary_hash, build, files, manifest, platform, trampoline_hash})`
- Key: Developer's `.pub` file

Full startup verification (`hl_verify_startup`):
1. Read developer public key from `.pub` file
2. Read and parse `package.sig`
3. Verify platform signature against pinned key
4. Verify app signature against developer key
5. Verify file hashes against embedded entries or filesystem
6. Return 0 (all valid) or -1 (any failure → refuse to start)

---

## 3. Capability Layer

Every capability is a C function that validates inputs before performing the operation. Application code (Lua/JS) can only access system resources through these functions.

### Filesystem (`cap/fs.c`)

- `hl_cap_fs_validate(cfg, path, err_msg)`. Rejects empty and absolute paths, `..` components, a first component `.hull`, and symlinks that are dangling or resolve outside the root (a per-component `lstat` walk); used by `blob.init` and `db.open`
- `hl_cap_fs_read(path, base_dir, ...)`. Read file within base directory
- `hl_cap_fs_write(path, base_dir, ...)`. Write file, auto-creates parent directories
- `hl_cap_fs_exists()` / `hl_cap_fs_delete()`. Existence check and deletion

All paths must be relative and resolve within the declared base directory.

### Database (`cap/db.c`)

- `hl_cap_db_query(cache, sql, params, callback)`. SELECT with parameterized binding
- `hl_cap_db_exec(cache, sql, params)`. INSERT/UPDATE/DELETE with parameterized binding
- `hl_cap_db_begin/commit/rollback(db)`. Explicit transaction control
- `db.batch(fn)`. Lua/JS API wrapping fn() in BEGIN IMMEDIATE..COMMIT

SQL is always a literal string from app code. Parameters are bound via SQLite's `sqlite3_bind_*` family. No string concatenation. SQL injection is structurally impossible.

**Prepared statement cache**: A 32-entry LRU cache (`HlStmtCache`) avoids repeated `sqlite3_prepare_v2()` calls for hot queries. Statements are reused via `sqlite3_reset()` + `sqlite3_clear_bindings()`.

**Performance PRAGMAs** (applied once at connection open via `hl_cap_db_init()`):

| PRAGMA | Value | Rationale |
|--------|-------|-----------|
| journal_mode | WAL | Concurrent readers during writes |
| synchronous | NORMAL | Sync on checkpoint only (safe in WAL mode) |
| foreign_keys | ON | Referential integrity |
| busy_timeout | 5000 | Wait 5s on lock contention |
| cache_size | -16384 | 16 MB page cache (vs 2 MB default) |
| temp_store | FILE | Temp tables, sorts and VACUUM spill to a private temp dir past the page cache |
| mmap_size | 268435456 | Memory-map up to 256 MB for reads |
| wal_autocheckpoint | 1000 | Checkpoint every ~4 MB of WAL |

**Shutdown**: `hl_cap_db_shutdown()` runs `PRAGMA optimize` and `wal_checkpoint(TRUNCATE)` for clean state.

### Crypto (`cap/crypto.c`)

All primitives backed by vendored TweetNaCl (770 lines, public domain):

- SHA-256, SHA-512 (hashing)
- HMAC-SHA256 (JWT/CSRF token signing)
- Base64url encode/decode (JWT encoding, no padding)
- PBKDF2 (key derivation)
- Ed25519 sign/verify/keypair (signatures)
- XSalsa20+Poly1305 secretbox (symmetric AEAD)
- Curve25519 box (asymmetric encryption)
- HMAC-SHA512/256 (authentication)
- `/dev/urandom` random bytes

Key material is zeroed from stack buffers after use via `hl_secure_zero()` (volatile memset, not optimizable away).

### Time (`cap/time.c`)

- `hl_cap_time_now()`. Unix timestamp (seconds)
- `hl_cap_time_now_ms()`. Milliseconds
- `hl_cap_time_clock()`. Monotonic clock (benchmarking)
- `hl_cap_time_date()` / `hl_cap_time_datetime()`. Formatted output

### Environment (`cap/env.c`)

- `hl_cap_env_get(name, config)`. Returns env var only if `name` is in the declared allowlist

Allowlist comes from manifest's `env` array (max 32 entries).

### HTTP Client (`cap/http.c`)

- `hl_cap_http_request(method, url, body, config)`. Outbound HTTP with host validation

Only hosts declared in manifest's `hosts` array are allowed.

### Tool (`cap/tool.c`). Build Mode Only

- `hl_tool_spawn(argv, ...)`. Fork/exec with compiler allowlist (`cc`, `gcc`, `clang`, `cosmocc`, `cosmoar`, `ar`)
- `hl_tool_find_files(dir, pattern)`. Recursive glob (skips dotdirs, vendor, node_modules)
- `hl_tool_copy()` / `hl_tool_mkdir()` / `hl_tool_rmdir()`. Filesystem ops with unveil validation

No shell invocation (`system()`, `popen()`). Only allowlisted executables can be spawned.

### Test (`cap/test.c`)

- In-process test runner. Direct router dispatch without TCP
- `test.get("/path")`, `test.post("/path", body)`. Simulate HTTP requests
- `test.eq(a, b)`, `test.ok(val)`, `test.err(fn, pattern)`. Assertions

---

## 4. Runtimes

Both runtimes implement a polymorphic vtable:

```c
typedef struct {
    int  (*init)(HlRuntime *rt, const void *config);
    int  (*load_app)(HlRuntime *rt, const char *filename);
    int  (*wire_routes_server)(HlRuntime *rt, KlServer *server, void *alloc_fn);
    int  (*extract_manifest)(HlRuntime *rt, HlManifest *out);
    void (*free_manifest_strings)(HlRuntime *rt, HlManifest *m);
    void (*destroy)(HlRuntime *rt);
} HlRuntimeVtable;
```

### Lua 5.4

**Sandboxing:**
- Custom allocator with per-request heap limit (default 64 MB)
- Globals removed: `io`, `os`, `loadfile`, `dofile`, `load`
- Custom `require()` resolves only from embedded stdlib registry
- Exceeding memory limit → NULL allocation → script error (not crash)

**Request dispatch:**
- KlRequest → Lua table (method, path, headers, body, params, ctx)
- Route handler called as Lua function (1-based index)
- Return marshaled via KlResponse builder

**Middleware context (`req.ctx`):**
- Middleware can set `req.ctx.session`, `req.ctx.user`, etc.
- After middleware returns, `req.ctx` is JSON-serialized and stored in `KlRequest.ctx` (void pointer)
- Next middleware or handler deserializes and merges `req.ctx` into a fresh table
- Size capped at 64KB to prevent unbounded allocation

### QuickJS

**Sandboxing:**
- Memory limit via `JS_SetMemoryLimit()` (default 64 MB)
- Stack limit via `JS_SetMaxStackSize()` (default 1 MB)
- Instruction-count interrupt handler for gas metering
- `eval()` disabled, no std/os module loading
- GC threshold (default 256 KB)

**Request dispatch:**
- KlRequest → JS object (method, path, headers, body, params, ctx)
- Route handler called as JS function
- Microtask queue drained after each request (`hl_js_run_jobs`)
- Instruction counter reset before each dispatch

**Middleware context (`req.ctx`):**
- Stored as the JS value itself (no JSON round-trip) on `KlRequest.ctx`, tracked per request
- Freed once the handler's `req` holds its own reference, on a middleware short-circuit, or when
  the response is sent (`HlRuntimeVtable.request_done`) - so a 404 / 405 Keel answers after a
  passing middleware keeps nothing, even on a connection that stays open
- Auth middleware attaches `{ sessionId, session }` or `{ token, claims }` to ctx

---

## 5. Standard Library

Embedded Lua/JS modules in `stdlib/`:

| Module | Purpose |
|--------|---------|
| `hull.json` | Canonical JSON encode/decode (sorted keys for deterministic signatures) |
| `hull.web.cookie` | Cookie parsing (`parse`) and serialization (`serialize`, `clear`) with secure defaults |
| `hull.web.middleware.session` | Server-side sessions backed by SQLite (create, load, update, destroy, cleanup) |
| `hull.jwt` | JWT HS256 sign/verify/decode. Constant-time signature comparison, no "none" algorithm |
| `hull.web.middleware.csrf` | Stateless CSRF tokens via HMAC-SHA256. Generate, verify, middleware factory |
| `hull.web.middleware.auth` | Authentication middleware factories. Session auth, JWT Bearer auth, login/logout helpers |
| `hull.template` | Compile-once render-many HTML template engine. Inheritance, includes, filters, auto-escaping |
| `hull.build` | Full build pipeline: extract platform, collect files, generate trampoline, compile, link, sign |
| `hull.verify` | Dual-layer signature verification (CLI tool) |
| `hull.inspect` | Display capabilities + signature status |
| `hull.manifest` | Extract and print manifest as JSON |
| `hull.sign_platform` | Sign platform libraries with per-arch hashes |

Stdlib modules are compiled into the binary as byte arrays in the sorted `hl_stdlib_entries[]` registry. They are resolved by the custom `require()` / module loader via `hl_vfs_find(platform_vfs, module_name)`.

### Template Compilation Pipeline

The template engine (`hull.template`) compiles HTML templates to native runtime functions:

```
Template source (.html file or string)
        ↓
    Lexer. Tokenize on {{ }}, {% %}, {{{ }}}, {# #}
        ↓
    Parser. Recursive descent → AST
        ↓
    Inheritance resolver. Extends → load parent → merge blocks
        ↓
    Include resolver. Inline partial AST nodes
        ↓
    Code generator. AST → native Lua or JS source string
        ↓
    C bridge. LuaL_loadbuffer (Lua) / JS_Eval (JS) → compiled function
        ↓
    Cache. Keyed by template name, reused across requests
```

The C bridge functions (`_template._compile` / `_template._load_raw`) live in the runtime module loaders (`runtime/lua/modules.c`, `runtime/js/modules.c`). They use the same trust model as stdlib module loading. Callable only from embedded stdlib code, not from user application code.

Template files are embedded at build time as raw byte arrays in the sorted `hl_app_entries[]` array (with `templates/` prefix) and looked up via `hl_vfs_find(app_vfs, "templates/name")`. In dev mode, templates are loaded from `app_dir/templates/` on disk.

---

## 6. Build Pipeline

### Compilation

Three supported compiler paths:

| Compiler | Target | Binary Type |
|----------|--------|-------------|
| `gcc` / `clang` | Linux | ELF (platform-specific) |
| `gcc` / `clang` | macOS | Mach-O (platform-specific) |
| `cosmocc` | Any x86_64/aarch64 | APE (Actually Portable Executable) |

### Build Sequence (`hull build`)

1. Extract `libhull_platform.a` from embedded assets
2. Extract `app_main.c` template
3. Collect app source files (Lua/JS/HTML/CSS)
4. Generate sorted `app_registry.c`. Xxd byte arrays of all app files (sorted by name for VFS binary search)
5. Generate `app_main.c` from template + route registry
6. Compile `app_main.c` + `app_registry.c` with selected compiler
7. Link against `libhull_platform.a`
8. Sign with Ed25519: file hashes + binary hash + build metadata → `package.sig`

### Platform Library

`libhull_platform.a` contains everything except `main.c` and build-tool-specific code:
- Keel HTTP server
- Lua 5.4 + QuickJS runtimes
- All capability modules
- SQLite
- mbedTLS (TLS client)
- TweetNaCl (Ed25519, NaCl crypto)
- Sandbox (pledge/unveil polyfill)

The platform library is signed separately (`platform.sig`) with the gethull.dev key.

### Multi-Architecture Cosmopolitan Builds

Cosmopolitan APE binaries are fat: they contain both x86_64 and aarch64 code. Building a fat platform archive requires two passes:

```bash
make platform-cosmo
```

This internally:
1. `make platform CC=x86_64-unknown-cosmo-cc` → `libhull_platform.x86_64-cosmo.a`
2. `make platform CC=aarch64-unknown-cosmo-cc` → `libhull_platform.aarch64-cosmo.a`
3. Both archives are placed in `build/` alongside `platform_cc` (contains `"cosmocc"`)

**At `hull build` time** (or dev mode), the build pipeline:
- Detects cosmo mode from the compiler name
- Finds both arch-specific archives in the hull binary directory or `build/`
- Places x86_64 archive as `tmpdir/libhull_platform.a`
- Places aarch64 archive as `tmpdir/.aarch64/libhull_platform.a`
- `cosmocc` automatically resolves the `.aarch64/` counterpart during linking

**Keel submodule integration:**
- Keel detects any cosmo compiler via `ifneq ($(findstring cosmo,$(CC)),)` → sets `COSMO=1`
- Only `CC=cosmocc` (fat compiler) sets `COSMO_FAT=1` → creates `.aarch64/libkeel.a`
- Single-arch compilers (`x86_64-unknown-cosmo-cc`) skip `.aarch64/` archive creation
- Plain `ar` is used instead of `cosmoar` (cosmoar fails with recursive `.aarch64/` lookups)

**Embedding for distribution:**
```bash
make platform-cosmo
make CC=cosmocc EMBED_PLATFORM=cosmo   # xxd both archives into embedded_platform.h
```

The embedded header contains `hl_embedded_platforms[]`. A self-describing metadata array with arch name, data pointer, and length for each platform archive.

---

## 7. Compiler/Platform Security Matrix

| Feature | gcc/clang (Linux) | gcc/clang (macOS) | cosmocc (APE) |
|---------|-------------------|-------------------|---------------|
| Stack protector | `-fstack-protector-strong` | `-fstack-protector-strong` | Built-in |
| Pledge (syscall filter) | jart/pledge (seccomp-bpf) | No-op | Native |
| Unveil (path restriction) | jart/pledge (landlock) | No-op | Native |
| ASLR | OS-provided | OS-provided | Static binary (N/A) |
| W^X enforcement | OS-provided | OS-provided | Cosmo enforces |
| Dynamic linking | Possible | Possible | Static only |
| LD_PRELOAD risk | Yes | Yes | N/A (static) |
| Cross-platform | Linux only | macOS only | Any x86_64/aarch64 |

### Defense Depth by Platform

**Linux (gcc/clang + jart/pledge):**
- Kernel sandbox: seccomp-bpf + Landlock (**strong**)
- C-level validation: always active
- Violation behavior: SIGKILL (unbypassable)

**Cosmopolitan APE (cosmocc):**
- Kernel sandbox: native pledge/unveil on Linux/FreeBSD/OpenBSD/Windows (**strong**)
- Static binary: no dynamic linking, no LD_PRELOAD (**eliminates class of attacks**)
- C-level validation: always active
- Violation behavior: SIGKILL

**macOS (gcc/clang):**
- Kernel sandbox: **Seatbelt** via `sandbox_init_with_parameters()` (deny-default SBPL profile built from manifest)
- Phase 1 (pledge) is a no-op on macOS. Seatbelt is irreversible, so the full profile is applied in phase 2
- Phase 2 builds dynamic SBPL with selective allows for app_dir, db files, manifest paths, network
- Violation behavior: EPERM (operation denied, process continues)
- C-level validation: defense-in-depth layer alongside Seatbelt
